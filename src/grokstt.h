#ifndef GROKSTT_H
#define GROKSTT_H

#include <stdbool.h>
#include <stddef.h>
#include <curl/curl.h>

typedef struct {
    unsigned char *data;
    size_t len;
} GROKSTT_CHUNK;

typedef struct {
    char *api_key;
    char *model;
    char *encoding;
    CURL *curl;
    bool connected;

    // Buffered audio chunks held until GROKSTT_FINALIZE_TURN
    GROKSTT_CHUNK *chunks;
    size_t chunk_count;
    size_t chunk_cap;
    size_t buffered_bytes;

    // Accumulated transcript pieces for the CURRENT turn only
    char *turn_text;
    size_t turn_len;
    size_t turn_cap;
} GROKSTT;

GROKSTT* GROKSTT_CREATE(const char *api_key, const char *model, const char *encoding);
bool GROKSTT_CONNECT(GROKSTT *ctx);
bool GROKSTT_SENDAUDIO(GROKSTT *ctx, const unsigned char *data, size_t len);
bool GROKSTT_FINISH(GROKSTT *ctx);
int GROKSTT_RECIEVE(GROKSTT *ctx, char *buffer, size_t max_len, size_t *out_len);
void GROKSTT_DESTROY(GROKSTT *ctx);
char *GROKSTT_PARSE(char *json);

void GROKSTT_BEGIN_TURN(GROKSTT *ctx);
bool GROKSTT_APPEND_TURN_TEXT(GROKSTT *ctx, const char *piece);
char *GROKSTT_TAKE_TURN_TEXT(GROKSTT *ctx);
bool GROKSTT_FINALIZE_TURN(GROKSTT *ctx);

#endif // GROKSTT_H
