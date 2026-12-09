#include "ollama.h"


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
        sb->pos = 0;
        sb->cap = 0;
        return -1;
    }
    sb->data[0] = '\0';
    sb->len = 0;
    sb->pos = 0;
    return 0;
}

static void OLLAMA_STRBUFFREE(OLLAMASTRBUF *sb)
{
    if (sb == NULL) return;
    if (sb->data != NULL) {
        free(sb->data);
        sb->data = NULL;
    }
    sb->len = 0;
    sb->pos = 0;
    sb->cap = 0;
}

static void OLLAMA_STRBUFCOMPACT(OLLAMASTRBUF *sb)
{
    if (sb == NULL || sb->data == NULL || sb->pos == 0) return;

    size_t unread = (sb->len >= sb->pos) ? (sb->len - sb->pos) : 0;
    if (unread > 0) {
        memmove(sb->data, sb->data + sb->pos, unread);
    }
    sb->len = unread;
    sb->pos = 0;
    sb->data[sb->len] = '\0';
}

static int OLLAMA_STRBUFAPPEND(OLLAMASTRBUF *sb, const char *str, size_t n)
{
    if (sb == NULL || sb->data == NULL) return -1;
    if (n == 0) return 0;

    if (sb->pos > 0 && sb->len + n + 1 > sb->cap && sb->pos >= sb->cap / 2) {
        OLLAMA_STRBUFCOMPACT(sb);
    }

    if (sb->len + n + 1 > sb->cap) {
        size_t newcap = (sb->cap > 0) ? sb->cap * 2 : 256;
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
                case '\"': if (OLLAMA_STRBUFAPPEND(&out, "\"", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case '\\': if (OLLAMA_STRBUFAPPEND(&out, "\\", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case '/':  if (OLLAMA_STRBUFAPPEND(&out, "/", 1) != 0)  { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 'b':  if (OLLAMA_STRBUFAPPEND(&out, "\b", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 'f':  if (OLLAMA_STRBUFAPPEND(&out, "\f", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 'n':  if (OLLAMA_STRBUFAPPEND(&out, "\n", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 'r':  if (OLLAMA_STRBUFAPPEND(&out, "\r", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 't':  if (OLLAMA_STRBUFAPPEND(&out, "\t", 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; } break;
                case 'u': {
                    unsigned int codepoint = 0;
                    if (sscanf(pos + 1, "%4x", &codepoint) == 1) {
                        char utf8[4];
                        if (codepoint <= 0x7F) {
                            utf8[0] = (char)codepoint;
                            if (OLLAMA_STRBUFAPPEND(&out, utf8, 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; }
                        } else if (codepoint <= 0x7FF) {
                            utf8[0] = (char)(0xC0 | ((codepoint >> 6) & 0x1F));
                            utf8[1] = (char)(0x80 | (codepoint & 0x3F));
                            if (OLLAMA_STRBUFAPPEND(&out, utf8, 2) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; }
                        } else {
                            utf8[0] = (char)(0xE0 | ((codepoint >> 12) & 0x0F));
                            utf8[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                            utf8[2] = (char)(0x80 | (codepoint & 0x3F));
                            if (OLLAMA_STRBUFAPPEND(&out, utf8, 3) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; }
                        }
                        pos += 4;
                    }
                    break;
                }
                default:
                    if (OLLAMA_STRBUFAPPEND(&out, pos, 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; }
                    break;
            }
        } else {
            if (OLLAMA_STRBUFAPPEND(&out, pos, 1) != 0) { OLLAMA_STRBUFFREE(&out); return NULL; }
        }
        pos++;
    }

    return out.data; /* Caller owns and must free() */
}

/* Emits complete sentences/clauses as soon as a boundary arrives */
static void OLLAMA_EXTRACTSENTENCES(OLLAMASTREAMCTX *ctx, const char *text)
{
    if (ctx == NULL || text == NULL || text[0] == '\0') return;

    if (OLLAMA_STRBUFAPPENDSTR(&ctx->sentencebuf, text) != 0) {
        ctx->parseerror = 1;
        return;
    }

    char *buf_start = ctx->sentencebuf.data + ctx->sentencebuf.pos;
    char *sent_start = buf_start;
    char *p = buf_start;

    while (*p != '\0') {
        int is_terminal = (*p == '.' || *p == '!' || *p == '?') &&
                          (*(p + 1) == ' ' || *(p + 1) == '\n' ||
                           *(p + 1) == '\t' || *(p + 1) == '\0');
        int is_newline_break = (*p == '\n');

        if (is_terminal || is_newline_break) {
            while (*sent_start == ' ' || *sent_start == '\t' || *sent_start == '\n') {
                sent_start++;
            }

            size_t sentence_len = (p >= sent_start) ? (size_t)(p - sent_start) + 1 : 0;
            if (sentence_len > 0) {
                char *sentence = (char *)malloc(sentence_len + 1);
                if (sentence == NULL) {
                    ctx->parseerror = 1;
                    return;
                }

                memcpy(sentence, sent_start, sentence_len);
                sentence[sentence_len] = '\0';

                if (is_newline_break && sentence_len > 0 && sentence[sentence_len - 1] == '\n') {
                    sentence[sentence_len - 1] = '\0';
                }

                char *next = p + 1;
                while (*next == ' ' || *next == '\t' || *next == '\n') {
                    next++;
                }

                ctx->sentencebuf.pos = (size_t)(next - ctx->sentencebuf.data);
                sent_start = next;
                p = next;

                if (sentence[0] != '\0' && ctx->sentencecallback != NULL) {
                    ctx->sentencecallback(sentence, ctx->userdata);
                }
                free(sentence);
                continue;
            }
        }
        p++;
    }

    if (ctx->sentencebuf.pos >= ctx->sentencebuf.len) {
        ctx->sentencebuf.pos = 0;
        ctx->sentencebuf.len = 0;
        ctx->sentencebuf.data[0] = '\0';
    } else if (ctx->sentencebuf.pos >= ctx->sentencebuf.cap / 2) {
        OLLAMA_STRBUFCOMPACT(&ctx->sentencebuf);
    }
}

/* Flushes any remaining partial sentence in sentencebuf */
static void OLLAMA_FLUSHSENTENCE(OLLAMASTREAMCTX *ctx)
{
    if (ctx == NULL || ctx->sentencebuf.data == NULL) return;

    if (ctx->sentencebuf.len > ctx->sentencebuf.pos) {
        if (ctx->sentencecallback != NULL) {
            ctx->sentencecallback(ctx->sentencebuf.data + ctx->sentencebuf.pos, ctx->userdata);
        }
    }
    ctx->sentencebuf.pos = 0;
    ctx->sentencebuf.len = 0;
    ctx->sentencebuf.data[0] = '\0';
}

static int OLLAMA_ISDONEJSONLINE(const char *jsonline)
{
    if (jsonline == NULL) return 0;
    const char *pos = strstr(jsonline, "\"done\"");
    if (pos == NULL) return 0;

    pos += strlen("\"done\"");
    while (*pos == ' ' || *pos == '\t' || *pos == ':') {
        pos++;
    }
    return (strncmp(pos, "true", 4) == 0);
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
    return LINKEDLIST_COUNT(list);
}

/* libcurl write callback to process NDJSON streaming lines */
static size_t OLLAMA_CURLWRITECB(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    size_t total = size * nmemb;
    OLLAMASTREAMCTX *ctx = (OLLAMASTREAMCTX *)userdata;
    if (ctx == NULL) return 0;

    if (OLLAMA_STRBUFAPPEND(&ctx->linebuf, ptr, total) != 0) {
        ctx->parseerror = 1;
        return 0;
    }

    char *newline = NULL;
    while ((newline = strchr(ctx->linebuf.data + ctx->linebuf.pos, '\n')) != NULL) {
        *newline = '\0';
        if (newline > (ctx->linebuf.data + ctx->linebuf.pos) && *(newline - 1) == '\r') {
            *(newline - 1) = '\0';
        }

        char *line = ctx->linebuf.data + ctx->linebuf.pos;
        if (line[0] != '\0') {
            char *chunk = OLLAMA_EXTRACTCONTENT(line);
            if (chunk != NULL) {
                if (chunk[0] != '\0') {
                    if (OLLAMA_STRBUFAPPENDSTR(&ctx->fullresponse, chunk) != 0) {
                        ctx->parseerror = 1;
                        free(chunk);
                        return 0;
                    }
                    if (ctx->tokencallback != NULL) {
                        ctx->tokencallback(chunk, ctx->userdata);
                    }
                    OLLAMA_EXTRACTSENTENCES(ctx, chunk);
                    if (ctx->parseerror != 0) {
                        free(chunk);
                        return 0;
                    }
                }
                free(chunk);
            }

            if (OLLAMA_ISDONEJSONLINE(line)) {
                OLLAMA_FLUSHSENTENCE(ctx);
            }
        }

        ctx->linebuf.pos = (size_t)(newline - ctx->linebuf.data) + 1;
    }

    if (ctx->linebuf.pos >= ctx->linebuf.len) {
        ctx->linebuf.pos = 0;
        ctx->linebuf.len = 0;
        ctx->linebuf.data[0] = '\0';
    } else if (ctx->linebuf.pos >= ctx->linebuf.cap / 2) {
        OLLAMA_STRBUFCOMPACT(&ctx->linebuf);
    }

    return total;
}

/* Serializes the OLLAMA struct and its linked-list history into a JSON request body */
static char *OLLAMA_BUILDPAYLOAD(OLLAMA *client)
{
    if (client == NULL) return NULL;

    OLLAMASTRBUF json;
    if (OLLAMA_STRBUFINIT(&json, 1024) != 0) return NULL;

    if (OLLAMA_STRBUFAPPENDSTR(&json, "{\"model\":") != 0 ||
        OLLAMA_JSONAPPENDESCAPED(&json, client->model) != 0 ||
        OLLAMA_STRBUFAPPENDSTR(&json, ",\"stream\":true,\"messages\":[") != 0) {
        OLLAMA_STRBUFFREE(&json);
        return NULL;
    }

    LINKEDLIST *chrono = LINKEDLIST_REVERT(client->history);
    if (chrono != NULL) {
        int first = 1;
        LINKEDLIST_RESET(chrono);
        while (LINKEDLIST_WALK(chrono)) {
            OLLAMAMESSAGE *msg = (OLLAMAMESSAGE *)LINKEDLIST_GET(chrono);
            if (msg == NULL || msg->role == NULL || msg->content == NULL) continue;

            if (!first) {
                if (OLLAMA_STRBUFAPPENDSTR(&json, ",") != 0) {
                    LINKEDLIST_FREE(chrono, NULL);
                    OLLAMA_STRBUFFREE(&json);
                    return NULL;
                }
            }
            first = 0;

            if (OLLAMA_STRBUFAPPENDSTR(&json, "{\"role\":") != 0 ||
                OLLAMA_JSONAPPENDESCAPED(&json, msg->role) != 0 ||
                OLLAMA_STRBUFAPPENDSTR(&json, ",\"content\":") != 0 ||
                OLLAMA_JSONAPPENDESCAPED(&json, msg->content) != 0 ||
                OLLAMA_STRBUFAPPENDSTR(&json, "}") != 0) {
                LINKEDLIST_FREE(chrono, NULL);
                OLLAMA_STRBUFFREE(&json);
                return NULL;
            }
        }
        LINKEDLIST_FREE(chrono, NULL);
    }

    if (OLLAMA_STRBUFAPPENDSTR(&json, "]}") != 0) {
        OLLAMA_STRBUFFREE(&json);
        return NULL;
    }

    return json.data;
}

static void OLLAMA_CLEANUPSTREAM(OLLAMA *client)
{
    if (client == NULL) return;

    if (client->multi != NULL && client->curl != NULL) {
        curl_multi_remove_handle(client->multi, client->curl);
    }
    if (client->multi != NULL) {
        curl_multi_cleanup(client->multi);
        client->multi = NULL;
    }
    if (client->headers != NULL) {
        curl_slist_free_all(client->headers);
        client->headers = NULL;
    }
    if (client->curl != NULL) {
        curl_easy_cleanup(client->curl);
        client->curl = NULL;
    }

    OLLAMA_STRBUFFREE(&client->ctx.linebuf);
    OLLAMA_STRBUFFREE(&client->ctx.sentencebuf);
    OLLAMA_STRBUFFREE(&client->ctx.fullresponse);
    memset(&client->ctx, 0, sizeof(client->ctx));

    if (client->endpoint != NULL) {
        free(client->endpoint);
        client->endpoint = NULL;
    }
    if (client->payload != NULL) {
        free(client->payload);
        client->payload = NULL;
    }

    client->stream_active = 0;
    client->still_running = 0;
    client->got_easy_res = 0;
    client->easy_res = CURLE_OK;
}

/* --- Public API Functions --- */

OLLAMA *OLLAMA_CREATE(const char *baseurl, const char *key, const char *model, size_t maxhistory)
{
    (void)key;

    OLLAMA *client = (OLLAMA *)malloc(sizeof(OLLAMA));
    if (client == NULL) return NULL;
    memset(client, 0, sizeof(OLLAMA));

    client->baseurl = OLLAMA_STRDUP(baseurl != NULL ? baseurl : OLLAMADEFAULTURL);
    client->model = OLLAMA_STRDUP(model != NULL ? model : OLLAMADEFAULTMODEL);
    client->history = LINKEDLIST_CREATE();
    client->maxhistory = maxhistory;
    client->key = OLLAMA_STRDUP(key != NULL ? key : "");

    if (client->baseurl == NULL || client->model == NULL || client->history == NULL) {
        OLLAMA_DESTROY(client);
        return NULL;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        OLLAMA_DESTROY(client);
        return NULL;
    }

    return client;
}

void OLLAMA_DESTROY(OLLAMA *client)
{
    if (client == NULL) return;

    OLLAMA_CLEANUPSTREAM(client);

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

    if (client->key != NULL) {
        free(client->key);
        client->key = NULL;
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

    if (LINKEDLIST_INSERT(client->history, msg) != 0) {
        OLLAMA_FREEMESSAGE(msg);
        return -1;
    }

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

int OLLAMA_CHATSTREAM(
    OLLAMA *client,
    const char *prompt,
    OLLAMATOKENCALLBACK tokencallback,
    OLLAMASENTENCECALLBACK sentencecallback,
    OLLAMACOMPLETECALLBACK completecallback,
    void *userdata
)
{
    if (client == NULL) return -1;

    if (prompt != NULL) {
        if (client->stream_active) {
            OLLAMA_CLEANUPSTREAM(client);
        }

        if (OLLAMA_ADDHISTORY(client, "user", prompt) != 0) {
            return -1;
        }

        client->payload = OLLAMA_BUILDPAYLOAD(client);
        if (client->payload == NULL) return -1;

        size_t urllen = strlen(client->baseurl) + strlen("/api/chat") + 1;
        client->endpoint = (char *)malloc(urllen);
        if (client->endpoint == NULL) {
            free(client->payload);
            client->payload = NULL;
            return -1;
        }
        snprintf(client->endpoint, urllen, "%s/api/chat", client->baseurl);

        client->curl = curl_easy_init();
        client->multi = curl_multi_init();
        if (client->curl == NULL || client->multi == NULL) {
            OLLAMA_CLEANUPSTREAM(client);
            return -1;
        }

        memset(&client->ctx, 0, sizeof(client->ctx));
        client->ctx.tokencallback = tokencallback;
        client->ctx.sentencecallback = sentencecallback;
        client->ctx.completecallback = completecallback;
        client->ctx.userdata = userdata;

        if (OLLAMA_STRBUFINIT(&client->ctx.linebuf, 512) != 0 ||
            OLLAMA_STRBUFINIT(&client->ctx.sentencebuf, 256) != 0 ||
            OLLAMA_STRBUFINIT(&client->ctx.fullresponse, 1024) != 0) {
            OLLAMA_CLEANUPSTREAM(client);
            return -1;
        }
        client->headers = curl_slist_append(NULL, "Content-Type: application/json");
        if (client->headers == NULL) {
            OLLAMA_CLEANUPSTREAM(client);
            return -1;
        }
        
        
        const char *prefix = "API-Key: ";
	size_t len = strlen(prefix) + strlen(client->key) + 1;

	char *apikeyheader = malloc(len);
	if (!apikeyheader) {
	    E("Error: Handle allocation failure!");
	    return -1;
	}

	snprintf(apikeyheader, len, "%s%s", prefix, client->key);

        client->headers = curl_slist_append(client->headers, apikeyheader);

        curl_easy_setopt(client->curl, CURLOPT_URL, client->endpoint);
        curl_easy_setopt(client->curl, CURLOPT_HTTPHEADER, client->headers);
        curl_easy_setopt(client->curl, CURLOPT_POSTFIELDS, client->payload);
        curl_easy_setopt(client->curl, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(client->curl, CURLOPT_BUFFERSIZE, 1024L);
        curl_easy_setopt(client->curl, CURLOPT_WRITEFUNCTION, OLLAMA_CURLWRITECB);
        curl_easy_setopt(client->curl, CURLOPT_WRITEDATA, &client->ctx);

        curl_multi_add_handle(client->multi, client->curl);

        client->stream_active = 1;
        client->still_running = 1;
        client->got_easy_res = 0;
        client->easy_res = CURLE_OK;
        
        free(apikeyheader);
    }

    if (!client->stream_active) {
        return 0;
    }

    CURLMcode mres = CURLM_OK;
    if (client->still_running) {
        mres = curl_multi_perform(client->multi, &client->still_running);
        if (mres != CURLM_OK) {
            OLLAMA_CLEANUPSTREAM(client);
            return -1;
        }
    }

    CURLMsg *msg = NULL;
    int msgs_left = 0;
    while ((msg = curl_multi_info_read(client->multi, &msgs_left)) != NULL) {
        if (msg->msg == CURLMSG_DONE && msg->easy_handle == client->curl) {
            client->easy_res = msg->data.result;
            client->got_easy_res = 1;
            client->still_running = 0;
        }
    }

    if (client->still_running) {
        int numfds = 0;
        mres = curl_multi_poll(client->multi, NULL, 0, 0, &numfds);
        if (mres != CURLM_OK) {
            OLLAMA_CLEANUPSTREAM(client);
            return -1;
        }
        return 1;
    }

    long httpcode = 0;
    curl_easy_getinfo(client->curl, CURLINFO_RESPONSE_CODE, &httpcode);

    int status = 0;
    if (mres != CURLM_OK || !client->got_easy_res || client->easy_res != CURLE_OK ||
        client->ctx.parseerror != 0 || httpcode < 200 || httpcode >= 300) {
        status = -1;
    } else {
        OLLAMA_FLUSHSENTENCE(&client->ctx);

        if (client->ctx.fullresponse.data != NULL && client->ctx.fullresponse.len > 0) {
            if (OLLAMA_ADDHISTORY(client, "assistant", client->ctx.fullresponse.data) != 0) {
                status = -1;
            }
            if (client->ctx.completecallback != NULL) {
                client->ctx.completecallback(client->ctx.fullresponse.data, client->ctx.userdata);
            }
        }
    }

    OLLAMA_CLEANUPSTREAM(client);
    return status;
}
