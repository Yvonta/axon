#include "grokstt.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef GROKSTT_DEBUG
#define GROKSTT_DEBUG 0
#endif

static bool wait_socket_writable(CURL *curl, int timeout_ms) {
    curl_socket_t sock = CURL_SOCKET_BAD;
    CURLcode info_res = curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);
    if (info_res != CURLE_OK || sock == CURL_SOCKET_BAD) {
        return false;
    }

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLOUT;
    pfd.revents = 0;

    int rc;
    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);

    return (rc > 0) && ((pfd.revents & POLLOUT) != 0);
}

static void drain_incoming_quietly(CURL *curl) {
    if (!curl) return;
    char tmp[4096];
    size_t n = 0;
    const struct curl_ws_frame *meta = NULL;
    while (curl_ws_recv(curl, tmp, sizeof(tmp) - 1, &n, &meta) == CURLE_OK && n > 0) {
        // Let libcurl consume protocol/TLS frames so the socket can make progress
    }
}

static bool wait_socket_ready(CURL *curl, int timeout_ms) {
    curl_socket_t sock = CURL_SOCKET_BAD;
    CURLcode info_res = curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);
    if (info_res != CURLE_OK || sock == CURL_SOCKET_BAD) {
        return false;
    }

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLIN | POLLOUT;
    pfd.revents = 0;

    int rc;
    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);

    return (rc > 0) && ((pfd.revents & (POLLIN | POLLOUT)) != 0) &&
           ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0);
}

static bool ws_send_all(CURL *curl, const void *buf, size_t len, unsigned int flags) {
    const unsigned char *ptr = (const unsigned char *)buf;
    size_t total = 0;
    int again_retries = 0;

    while (total < len) {
        size_t sent = 0;
        CURLcode res = curl_ws_send(curl, ptr + total, len - total, &sent, 0, flags);

        if (res == CURLE_AGAIN) {
            drain_incoming_quietly(curl);
            if (++again_retries > 50 || !wait_socket_ready(curl, 75)) {
                fprintf(stderr, "WebSocket send failed: %s\n", curl_easy_strerror(res));
                return false;
            }
            continue;
        }

        if (res != CURLE_OK) {
            fprintf(stderr, "WebSocket send failed: %s\n", curl_easy_strerror(res));
            return false;
        }

        again_retries = 0;
        total += sent;
    }
    return true;
}

static void grokstt_clear_buffer(GROKSTT *ctx) {
    if (!ctx) return;
    for (size_t i = 0; i < ctx->chunk_count; i++) {
        free(ctx->chunks[i].data);
    }
    free(ctx->chunks);
    ctx->chunks = NULL;
    ctx->chunk_count = 0;
    ctx->chunk_cap = 0;
    ctx->buffered_bytes = 0;
}

static void grokstt_reset_turn_text(GROKSTT *ctx) {
    if (!ctx) return;
    free(ctx->turn_text);
    ctx->turn_text = NULL;
    ctx->turn_len = 0;
    ctx->turn_cap = 0;
}

static void grokstt_pump_messages(GROKSTT *ctx) {
    char msg[8192];
    size_t out_len = 0;

    while (GROKSTT_RECIEVE(ctx, msg, sizeof(msg), &out_len) > 0) {
        char *piece = GROKSTT_PARSE(msg);
        if (piece) {
            GROKSTT_APPEND_TURN_TEXT(ctx, piece);
            free(piece);
        }
    }
}

void GROKSTT_BEGIN_TURN(GROKSTT *ctx) {
    if (!ctx) return;
    grokstt_reset_turn_text(ctx);
    grokstt_clear_buffer(ctx);
}

bool GROKSTT_APPEND_TURN_TEXT(GROKSTT *ctx, const char *piece) {
    if (!ctx || !piece || piece[0] == '\0') return true;

    while (*piece == ' ' || *piece == '\t' || *piece == '\n' || *piece == '\r') {
        piece++;
    }
    if (*piece == '\0') return true;

    size_t piece_len = strlen(piece);
    bool need_space = (ctx->turn_len > 0 && ctx->turn_text[ctx->turn_len - 1] != ' ');
    size_t add_len = piece_len + (need_space ? 1 : 0);

    if (ctx->turn_len + add_len + 1 > ctx->turn_cap) {
        size_t new_cap = (ctx->turn_cap == 0) ? 256 : ctx->turn_cap * 2;
        while (new_cap < ctx->turn_len + add_len + 1) {
            new_cap *= 2;
        }
        char *grown = (char *)realloc(ctx->turn_text, new_cap);
        if (!grown) return false;
        ctx->turn_text = grown;
        ctx->turn_cap = new_cap;
    }

    if (need_space) {
        ctx->turn_text[ctx->turn_len++] = ' ';
    }
    memcpy(ctx->turn_text + ctx->turn_len, piece, piece_len);
    ctx->turn_len += piece_len;
    ctx->turn_text[ctx->turn_len] = '\0';
    return true;
}

char *GROKSTT_TAKE_TURN_TEXT(GROKSTT *ctx) {
    if (!ctx || !ctx->turn_text || ctx->turn_len == 0) {
        grokstt_reset_turn_text(ctx);
        return NULL;
    }

    char *out = ctx->turn_text;
    ctx->turn_text = NULL;
    ctx->turn_len = 0;
    ctx->turn_cap = 0;
    return out;
}

GROKSTT* GROKSTT_CREATE(const char *api_key, const char *model, const char *encoding) {
    GROKSTT *ctx = (GROKSTT*)calloc(1, sizeof(GROKSTT));
    if (!ctx) return NULL;

    ctx->api_key = api_key ? strdup(api_key) : strdup("");
    ctx->model = model ? strdup(model) : strdup("grok-voice-transcribe-2.0");
    ctx->encoding = encoding ? strdup(encoding) : strdup("pcm");
    ctx->curl = NULL;
    ctx->connected = false;
    ctx->chunks = NULL;
    ctx->chunk_count = 0;
    ctx->chunk_cap = 0;
    ctx->buffered_bytes = 0;
    ctx->turn_text = NULL;
    ctx->turn_len = 0;
    ctx->turn_cap = 0;

    curl_global_init(CURL_GLOBAL_ALL);
    return ctx;
}

bool GROKSTT_CONNECT(GROKSTT *ctx) {
    if (!ctx) return false;

    ctx->curl = curl_easy_init();
    if (!ctx->curl) return false;

    char url[512];
    snprintf(url, sizeof(url), "wss://api.x.ai/v1/stt?model=%s&encoding=%s", ctx->model, ctx->encoding);

    struct curl_slist *headers = NULL;
    char auth_header[512];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", ctx->api_key);
    headers = curl_slist_append(headers, auth_header);

    curl_easy_setopt(ctx->curl, CURLOPT_URL, url);
    curl_easy_setopt(ctx->curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(ctx->curl, CURLOPT_CONNECT_ONLY, 2L);

    CURLcode res = curl_easy_perform(ctx->curl);
    curl_slist_free_all(headers);

    if (res != CURLE_OK) {
        fprintf(stderr, "Grok STT Connection failed: %s\n", curl_easy_strerror(res));
        curl_easy_cleanup(ctx->curl);
        ctx->curl = NULL;
        ctx->connected = false;
        return false;
    }

    ctx->connected = true;
    return true;
}

bool GROKSTT_SENDAUDIO(GROKSTT *ctx, const unsigned char *data, size_t len) {
    if (!ctx || !ctx->connected) return false;
    if (!data || len == 0) return true;

    if (ctx->chunk_count >= ctx->chunk_cap) {
        if (ctx->chunk_cap > (SIZE_MAX / 2) / sizeof(GROKSTT_CHUNK)) {
            fprintf(stderr, "STT audio buffer capacity overflow\n");
            return false;
        }
        size_t new_cap = (ctx->chunk_cap == 0) ? 64 : ctx->chunk_cap * 2;
        GROKSTT_CHUNK *grown = (GROKSTT_CHUNK *)realloc(
            ctx->chunks, new_cap * sizeof(GROKSTT_CHUNK)
        );
        if (!grown) {
            fprintf(stderr, "Failed to grow STT audio buffer\n");
            return false;
        }
        ctx->chunks = grown;
        ctx->chunk_cap = new_cap;
    }

    unsigned char *copy = (unsigned char *)malloc(len);
    if (!copy) {
        fprintf(stderr, "Failed to allocate STT audio chunk\n");
        return false;
    }
    memcpy(copy, data, len);

    ctx->chunks[ctx->chunk_count].data = copy;
    ctx->chunks[ctx->chunk_count].len = len;
    ctx->chunk_count++;
    ctx->buffered_bytes += len;
    return true;
}

bool GROKSTT_FINISH(GROKSTT *ctx) {
    if (!ctx || !ctx->connected || !ctx->curl) return false;

    size_t sent = 0;
    CURLcode res = curl_ws_send(ctx->curl, "", 0, &sent, 0, CURLWS_CLOSE);
    ctx->connected = false;
    return (res == CURLE_OK);
}

int GROKSTT_RECIEVE(GROKSTT *ctx, char *buffer, size_t max_len, size_t *out_len) {
    if (!ctx || !ctx->connected || !ctx->curl || !buffer || max_len == 0 || !out_len) {
        return -1;
    }

    *out_len = 0;
    const struct curl_ws_frame *meta = NULL;
    CURLcode res = curl_ws_recv(ctx->curl, buffer, max_len - 1, out_len, &meta);

    if (res == CURLE_AGAIN) {
        return 0;
    } else if (res != CURLE_OK) {
        return -1;
    }

    if (*out_len == 0) {
        return 0;
    }

    buffer[*out_len] = '\0';
#if GROKSTT_DEBUG
    fprintf(stderr, "[GROKSTT RAW] %s\n", buffer);
#endif

    return 1;
}

void GROKSTT_DESTROY(GROKSTT *ctx) {
    if (!ctx) return;

    grokstt_clear_buffer(ctx);
    grokstt_reset_turn_text(ctx);
    if (ctx->curl) {
        curl_easy_cleanup(ctx->curl);
        ctx->curl = NULL;
    }
    free(ctx->api_key);
    free(ctx->model);
    free(ctx->encoding);
    free(ctx);
    curl_global_cleanup();
}

char *GROKSTT_PARSE(char *json) {
    if (!json) return NULL;

    char *result = NULL;
    cJSON *root = cJSON_Parse(json);
    if (root != NULL) {
        cJSON *speech_final = cJSON_GetObjectItemCaseSensitive(root, "speech_final");
        if (cJSON_IsTrue(speech_final)) {
            cJSON *text_item = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(text_item) && (text_item->valuestring != NULL)) {
                result = strdup(text_item->valuestring);
            }
        }
        cJSON_Delete(root);
    }

    return result;
}

bool GROKSTT_FINALIZE_TURN(GROKSTT *ctx) {
    if (!ctx || !ctx->connected || !ctx->curl) return false;

    grokstt_pump_messages(ctx);

#if GROKSTT_DEBUG
    fprintf(stderr, "[GROKSTT FINALIZE] flushing %zu chunks (%zu bytes)\n",
            ctx->chunk_count, ctx->buffered_bytes);
#endif

    for (size_t i = 0; i < ctx->chunk_count; i++) {
        if (!ws_send_all(ctx->curl, ctx->chunks[i].data, ctx->chunks[i].len, CURLWS_BINARY)) {
            ctx->connected = false;
            return false;
        }
        if (i + 1 < ctx->chunk_count) {
            usleep(2000);
        }
    }

    const char *pkt = "{\"type\":\"finalize\"}";
    if (!ws_send_all(ctx->curl, pkt, strlen(pkt), CURLWS_TEXT)) {
        ctx->connected = false;
        return false;
    }

    grokstt_clear_buffer(ctx);

    // Poll up to ~2.0s for the server's finalized transcript
    int quiet_ticks_with_text = 0;
    for (int i = 0; i < 100; i++) {
        size_t before_len = ctx->turn_len;
        grokstt_pump_messages(ctx);
        if (ctx->turn_len > before_len) {
            quiet_ticks_with_text = 0;
        } else if (ctx->turn_len > 0) {
            quiet_ticks_with_text++;
            if (quiet_ticks_with_text >= 8) { // ~160ms quiet after receiving transcript
                break;
            }
        }
        usleep(20000);
    }

    return true;
}
