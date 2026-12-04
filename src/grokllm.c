#include "grokllm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include <cjson/cJSON.h>
#include <pthread.h>

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} grok_buf_t;

typedef struct {
    char *role;
    char *content;
} grok_msg_copy_t;

typedef struct grok_request_t {
    GROKLLM *client;

    // Snapshotted per-request config & callbacks
    char *base_url;
    char *api_key;
    char *model;
    float temperature;
    grok_token_cb on_token;
    grok_sentence_cb on_sentence;
    grok_complete_cb on_complete;
    void *userdata;

    // Snapshotted chronological history
    grok_msg_copy_t *msgs;
    size_t msg_count;

    // Dynamic streaming buffers
    grok_buf_t sse_buf;
    grok_buf_t sentence_buf;
    grok_buf_t full_response_buf;
    int buf_error;
} grok_request_t;

static int buf_append(grok_buf_t *buf, const char *data, size_t len) {
    if (!buf || (!data && len > 0)) {
        return 0;
    }
    if (len == 0) {
        if (!buf->data) {
            buf->data = malloc(1);
            if (!buf->data) return 0;
            buf->data[0] = '\0';
            buf->cap = 1;
        }
        return 1;
    }

    size_t needed = buf->len + len + 1;
    if (needed > buf->cap) {
        size_t new_cap = buf->cap > 0 ? buf->cap : 256;
        while (new_cap < needed) {
            if (new_cap > (size_t)-1 / 2) {
                new_cap = needed;
                break;
            }
            new_cap *= 2;
        }
        char *new_ptr = realloc(buf->data, new_cap);
        if (!new_ptr) {
            E("ERROR: realloc failed in buf_append");
            return 0;
        }
        buf->data = new_ptr;
        buf->cap = new_cap;
    }

    memcpy(buf->data + buf->len, data, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
    return 1;
}

static void buf_reset(grok_buf_t *buf) {
    if (!buf) return;
    buf->len = 0;
    if (buf->data && buf->cap > 0) {
        buf->data[0] = '\0';
    }
}

static void buf_free(grok_buf_t *buf) {
    if (!buf) return;
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

static int is_sentence_boundary(const char *p) {
    if (*p != '.' && *p != '!' && *p != '?') {
        return 0;
    }
    const char *next = p + 1;
    while (*next == '"' || *next == '\'' || *next == ')' || *next == ']') {
        next++;
    }
    return (*next == ' ' || *next == '\n' || *next == '\t' || *next == '\r' || *next == '\0');
}

static void extract_sentences(grok_request_t *req, const char *text, size_t text_len) {
    if (!req || req->buf_error || !text || text_len == 0) return;

    if (!buf_append(&req->sentence_buf, text, text_len)) {
        req->buf_error = 1;
        return;
    }

    char *start = req->sentence_buf.data;
    char *p = start;

    while (*p != '\0') {
        if (is_sentence_boundary(p)) {
            const char *end_p = p + 1;
            while (*end_p == '"' || *end_p == '\'' || *end_p == ')' || *end_p == ']') {
                end_p++;
            }

            size_t sentence_len = (size_t)(end_p - start);
            char *sentence = malloc(sentence_len + 1);
            if (sentence) {
                memcpy(sentence, start, sentence_len);
                sentence[sentence_len] = '\0';

                E("Extracted sentence: %s", sentence);
                if (req->on_sentence) {
                    req->on_sentence(sentence, req->userdata);
                }
                free(sentence);
            }

            p = (char *)end_p;
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
                p++;
            }
            start = p;
        } else {
            p++;
        }
    }

    if (start != req->sentence_buf.data) {
        size_t rem_len = (size_t)((req->sentence_buf.data + req->sentence_buf.len) - start);
        memmove(req->sentence_buf.data, start, rem_len + 1);
        req->sentence_buf.len = rem_len;
    }
}

static void parse_sse_line(grok_request_t *req, const char *line) {
    if (strncmp(line, "data:", 5) != 0) return;
    const char *json_str = line + 5;
    while (*json_str == ' ') json_str++;

    if (strcmp(json_str, "[DONE]") == 0) {
        E("Received [DONE] stream marker.");
        if (!req->buf_error && req->sentence_buf.len > 0 && req->on_sentence) {
            req->on_sentence(req->sentence_buf.data, req->userdata);
            buf_reset(&req->sentence_buf);
        }
        return;
    }

    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        E("Failed to parse SSE JSON: %s", json_str);
        return;
    }

    cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (error) {
        cJSON *err_msg = cJSON_GetObjectItemCaseSensitive(error, "message");
        if (cJSON_IsString(err_msg) && err_msg->valuestring) {
            E("API ERROR RETURNED: %s", err_msg->valuestring);
        } else {
            E("API ERROR RETURNED (Unknown format)");
        }
        cJSON_Delete(root);
        return;
    }

    cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    if (cJSON_IsArray(choices)) {
        cJSON *first_choice = cJSON_GetArrayItem(choices, 0);
        if (first_choice) {
            cJSON *delta = cJSON_GetObjectItemCaseSensitive(first_choice, "delta");
            if (delta) {
                cJSON *content = cJSON_GetObjectItemCaseSensitive(delta, "content");
                if (cJSON_IsString(content) && (content->valuestring != NULL)) {
                    const char *token = content->valuestring;
                    size_t token_len = strlen(token);

                    if (!req->buf_error) {
                        if (!buf_append(&req->full_response_buf, token, token_len)) {
                            req->buf_error = 1;
                        }
                    }

                    if (req->on_token) {
                        req->on_token(token, req->userdata);
                    }
                    extract_sentences(req, token, token_len);
                }
            }
        }
    }

    cJSON_Delete(root);
}

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total_size = size * nmemb;
    grok_request_t *req = (grok_request_t *)userdata;

    if (req->buf_error || !buf_append(&req->sse_buf, ptr, total_size)) {
        req->buf_error = 1;
        return 0;
    }

    char *line_start = req->sse_buf.data;
    char *line_end;

    while ((line_end = strchr(line_start, '\n')) != NULL) {
        *line_end = '\0';

        char *eff_end = line_end;
        if (eff_end > line_start && *(eff_end - 1) == '\r') {
            eff_end--;
            *eff_end = '\0';
        }

        if ((size_t)(eff_end - line_start) > 0) {
            parse_sse_line(req, line_start);
        }

        line_start = line_end + 1;
    }

    size_t processed_len = (size_t)(line_start - req->sse_buf.data);
    size_t remaining_len = req->sse_buf.len - processed_len;

    if (remaining_len > 0) {
        memmove(req->sse_buf.data, line_start, remaining_len);
    }
    req->sse_buf.len = remaining_len;
    if (req->sse_buf.data) {
        req->sse_buf.data[req->sse_buf.len] = '\0';
    }

    return total_size;
}

static void free_request(grok_request_t *req) {
    if (!req) return;
    buf_free(&req->sse_buf);
    buf_free(&req->sentence_buf);
    buf_free(&req->full_response_buf);

    free(req->base_url);
    free(req->api_key);
    free(req->model);

    if (req->msgs) {
        for (size_t i = 0; i < req->msg_count; i++) {
            free(req->msgs[i].role);
            free(req->msgs[i].content);
        }
        free(req->msgs);
    }

    free(req);
}

static void grok_free_message(void *data) {
    grok_msg_copy_t *msg = (grok_msg_copy_t *)data;
    if (!msg) {
        return;
    }
    free(msg->role);
    free(msg->content);
    free(msg);
}

static int snapshot_request(GROKLLM *client, grok_request_t *req,
                            grok_token_cb ontoken, grok_sentence_cb onsentence,
                            grok_complete_cb oncomplete, void *userdata) {
    pthread_mutex_lock(&client->lock);

    req->base_url = strdup(client->base_url ? client->base_url : "");
    req->api_key = strdup(client->api_key ? client->api_key : "");
    req->model = strdup(client->model ? client->model : "grok-4.7");
    req->temperature = client->temperature;
    req->on_token = ontoken;
    req->on_sentence = onsentence;
    req->on_complete = oncomplete;
    req->userdata = userdata;

    if (!req->base_url || !req->api_key || !req->model) {
        pthread_mutex_unlock(&client->lock);
        return 0;
    }

    if (client->history && client->message_count > 0) {
        size_t count = client->message_count;
        grok_msg_copy_t *arr = calloc(count, sizeof(grok_msg_copy_t));
        if (!arr) {
            pthread_mutex_unlock(&client->lock);
            return 0;
        }

        size_t idx = count;
        LINKEDLIST_RESET(client->history);
        while (LINKEDLIST_WALK(client->history) && idx > 0) {
            grok_msg_copy_t *src = (grok_msg_copy_t *)LINKEDLIST_GET(client->history);
            if (!src || !src->role || !src->content) continue;
            idx--;
            arr[idx].role = strdup(src->role);
            arr[idx].content = strdup(src->content);
            if (!arr[idx].role || !arr[idx].content) {
                for (size_t j = idx; j < count; j++) {
                    free(arr[j].role);
                    free(arr[j].content);
                }
                free(arr);
                pthread_mutex_unlock(&client->lock);
                return 0;
            }
        }

        if (idx > 0) {
            size_t valid = count - idx;
            memmove(arr, arr + idx, valid * sizeof(grok_msg_copy_t));
            req->msgs = arr;
            req->msg_count = valid;
        } else {
            req->msgs = arr;
            req->msg_count = count;
        }
    }

    pthread_mutex_unlock(&client->lock);
    return 1;
}

static char *grok_build_json_body(const grok_request_t *req) {
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        E("ERROR: cJSON_CreateObject failed");
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", req->model);
    cJSON_AddBoolToObject(root, "stream", 1);
    cJSON_AddNumberToObject(root, "temperature", req->temperature);

    cJSON *messages = cJSON_AddArrayToObject(root, "messages");
    if (!messages) {
        cJSON_Delete(root);
        return NULL;
    }

    for (size_t i = 0; i < req->msg_count; i++) {
        cJSON *msg_obj = cJSON_CreateObject();
        if (!msg_obj) {
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddStringToObject(msg_obj, "role", req->msgs[i].role);
        cJSON_AddStringToObject(msg_obj, "content", req->msgs[i].content);
        cJSON_AddItemToArray(messages, msg_obj);
    }

    char *json_body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_body) {
        E("ERROR: cJSON_PrintUnformatted failed");
        return NULL;
    }

    return json_body;
}

static void grok_cleanup_stream(GROKLLM *client) {
    if (!client) return;

    if (client->multi && client->curl) {
        curl_multi_remove_handle(client->multi, client->curl);
    }
    if (client->multi) {
        curl_multi_cleanup(client->multi);
        client->multi = NULL;
    }
    if (client->headers) {
        curl_slist_free_all(client->headers);
        client->headers = NULL;
    }
    if (client->curl) {
        curl_easy_cleanup(client->curl);
        client->curl = NULL;
    }

    free(client->endpoint);
    client->endpoint = NULL;

    free(client->auth_hdr);
    client->auth_hdr = NULL;

    free(client->json_body);
    client->json_body = NULL;

    if (client->active_req) {
        free_request(client->active_req);
        client->active_req = NULL;
    }

    client->stream_active = 0;
    client->still_running = 0;
    client->got_easy_res = 0;
    client->easy_res = CURLE_OK;
}

static void clear_history_locked(GROKLLM *v) {
    if (!v || !v->history) return;
    LINKEDLIST_FREE(v->history, grok_free_message);
    v->history = LINKEDLIST_CREATE();
    v->message_count = 0;
}

GROKLLM *GROKLLM_CREATE(const char *base_url, const char *api_key, const char *model, size_t maxhistory) {
    E("Initializing grok client with model: %s", model ? model : "grok-4.7");
    GROKLLM *v = calloc(1, sizeof(GROKLLM));
    if (!v) {
        return NULL;
    }

    if (pthread_mutex_init(&v->lock, NULL) != 0) {
        free(v);
        return NULL;
    }
    if (pthread_cond_init(&v->cond, NULL) != 0) {
        pthread_mutex_destroy(&v->lock);
        free(v);
        return NULL;
    }

    v->api_key = strdup(api_key ? api_key : "");
    v->model = strdup(model ? model : "grok-4.7");
    v->base_url = strdup(base_url ? base_url : "https://api.x.ai");
    v->temperature = 0.7f;
    v->maxhistory = maxhistory;
    v->history = LINKEDLIST_CREATE();
    v->message_count = 0;
    v->active_streams = 0;

    if (!v->api_key || !v->model || !v->base_url || !v->history) {
        GROKLLM_DESTROY(v);
        return NULL;
    }
    return v;
}

int GROKLLM_ADDHISTORY(GROKLLM *v, const char *role, const char *content) {
    if (!v || !role || !content) {
        return 0;
    }

    pthread_mutex_lock(&v->lock);

    if (!v->history) {
        pthread_mutex_unlock(&v->lock);
        return 0;
    }

    if (v->maxhistory == 0) {
        clear_history_locked(v);
        pthread_mutex_unlock(&v->lock);
        return 1;
    }

    grok_msg_copy_t *msg = calloc(1, sizeof(grok_msg_copy_t));
    if (!msg) {
        pthread_mutex_unlock(&v->lock);
        return 0;
    }

    msg->role = strdup(role);
    msg->content = strdup(content);
    if (!msg->role || !msg->content) {
        grok_free_message(msg);
        pthread_mutex_unlock(&v->lock);
        return 0;
    }

    LINKEDLIST_INSERT(v->history, msg);
    v->message_count++;

    while (v->message_count > v->maxhistory) {
        grok_msg_copy_t *oldest = (grok_msg_copy_t *)LINKEDLIST_POPOLDEST(v->history);
        if (!oldest) {
            break;
        }
        grok_free_message(oldest);
        v->message_count--;
    }

    pthread_mutex_unlock(&v->lock);
    return 1;
}

void GROKLLM_CLEARHISTORY(GROKLLM *v) {
    if (!v) return;
    pthread_mutex_lock(&v->lock);
    clear_history_locked(v);
    pthread_mutex_unlock(&v->lock);
    E("Cleared client conversation history.");
}

void GROKLLM_DESTROY(GROKLLM *v) {
    if (!v) return;

    E("Freeing grok client instance");

    grok_cleanup_stream(v);

    pthread_mutex_lock(&v->lock);
    while (v->active_streams > 0) {
        pthread_cond_wait(&v->cond, &v->lock);
    }

    if (v->history) {
        LINKEDLIST_FREE(v->history, grok_free_message);
        v->history = NULL;
    }
    v->message_count = 0;

    free(v->base_url);
    free(v->api_key);
    free(v->model);
    v->base_url = NULL;
    v->api_key = NULL;
    v->model = NULL;

    pthread_mutex_unlock(&v->lock);
    pthread_cond_destroy(&v->cond);
    pthread_mutex_destroy(&v->lock);
    free(v);
}

int GROKLLM_CHATSTREAM(
    GROKLLM *v,
    const char *userprompt,
    grok_token_cb ontoken,
    grok_sentence_cb onsentence,
    grok_complete_cb oncomplete,
    void *userdata
) {
    if (!v) {
        E("ERROR: grok_stream_chat called with invalid client");
        return -1;
    }

    if (userprompt != NULL) {
        if (v->stream_active) {
            grok_cleanup_stream(v);
        }

        if (!GROKLLM_ADDHISTORY(v, "user", userprompt)) {
            return -1;
        }

        grok_request_t *req = calloc(1, sizeof(grok_request_t));
        if (!req) {
            E("ERROR: Failed to allocate grok_request_t");
            return -1;
        }
        req->client = v;

        if (!snapshot_request(v, req, ontoken, onsentence, oncomplete, userdata)) {
            E("ERROR: Failed to snapshot request state");
            free_request(req);
            return -1;
        }

        const char *uri = "/v1/chat/completions";
        size_t urllen = strlen(req->base_url) + strlen(uri) + 1;
        v->endpoint = malloc(urllen);
        if (!v->endpoint) {
            free_request(req);
            return -1;
        }
        snprintf(v->endpoint, urllen, "%s%s", req->base_url, uri);

        const char *prefix = "Authorization: Bearer ";
        size_t auth_len = strlen(prefix) + strlen(req->api_key) + 1;
        v->auth_hdr = malloc(auth_len);
        if (!v->auth_hdr) {
            grok_cleanup_stream(v);
            free_request(req);
            return -1;
        }
        snprintf(v->auth_hdr, auth_len, "%s%s", prefix, req->api_key);

        v->json_body = grok_build_json_body(req);
        if (!v->json_body) {
            grok_cleanup_stream(v);
            free_request(req);
            return -1;
        }

        v->curl = curl_easy_init();
        v->multi = curl_multi_init();
        if (!v->curl || !v->multi) {
            grok_cleanup_stream(v);
            free_request(req);
            return -1;
        }

        v->headers = curl_slist_append(v->headers, "Content-Type: application/json");
        v->headers = curl_slist_append(v->headers, v->auth_hdr);
        if (!v->headers) {
            grok_cleanup_stream(v);
            free_request(req);
            return -1;
        }

        curl_easy_setopt(v->curl, CURLOPT_URL, v->endpoint);
        curl_easy_setopt(v->curl, CURLOPT_HTTPHEADER, v->headers);
        curl_easy_setopt(v->curl, CURLOPT_POSTFIELDS, v->json_body);
        curl_easy_setopt(v->curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
        curl_easy_setopt(v->curl, CURLOPT_WRITEDATA, req);
        curl_easy_setopt(v->curl, CURLOPT_TIMEOUT, 60L);

        curl_multi_add_handle(v->multi, v->curl);

        v->active_req = req;
        v->stream_active = 1;
        v->still_running = 1;
        v->got_easy_res = 0;
        v->easy_res = CURLE_OK;
    }

    if (!v->stream_active) {
        return 0;
    }

    CURLMcode mres = CURLM_OK;
    if (v->still_running) {
        mres = curl_multi_perform(v->multi, &v->still_running);
        if (mres != CURLM_OK) {
            E("CURLM ERROR: %s", curl_multi_strerror(mres));
            grok_cleanup_stream(v);
            return -1;
        }
    }

    CURLMsg *msg = NULL;
    int msgs_left = 0;
    while ((msg = curl_multi_info_read(v->multi, &msgs_left)) != NULL) {
        if (msg->msg == CURLMSG_DONE && msg->easy_handle == v->curl) {
            v->easy_res = msg->data.result;
            v->got_easy_res = 1;
            v->still_running = 0;
        }
    }

    if (v->still_running) {
        int numfds = 0;
        mres = curl_multi_poll(v->multi, NULL, 0, 0, &numfds);
        if (mres != CURLM_OK) {
            E("CURLM POLL ERROR: %s", curl_multi_strerror(mres));
            grok_cleanup_stream(v);
            return -1;
        }
        return 1;
    }

    long http_code = 0;
    curl_easy_getinfo(v->curl, CURLINFO_RESPONSE_CODE, &http_code);

    int status = 0;
    if (mres != CURLM_OK || !v->got_easy_res || v->easy_res != CURLE_OK ||
        !v->active_req || v->active_req->buf_error || http_code < 200 || http_code >= 300) {
        if (v->got_easy_res && v->easy_res != CURLE_OK) {
            E("CURL ERROR: %s (code %d)", curl_easy_strerror(v->easy_res), v->easy_res);
        } else if (http_code < 200 || http_code >= 300) {
            E("HTTP ERROR status code: %ld", http_code);
        }
        status = -1;
    } else {
        if (v->active_req->sentence_buf.len > 0 && v->active_req->on_sentence) {
            v->active_req->on_sentence(v->active_req->sentence_buf.data, v->active_req->userdata);
            buf_reset(&v->active_req->sentence_buf);
        }

        if (v->active_req->full_response_buf.data && v->active_req->full_response_buf.len > 0) {
            GROKLLM_ADDHISTORY(v, "assistant", v->active_req->full_response_buf.data);
            if (v->active_req->on_complete) {
                v->active_req->on_complete(v->active_req->full_response_buf.data, v->active_req->userdata);
            }
        }
    }

    grok_cleanup_stream(v);
    return status;
}
