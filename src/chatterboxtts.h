/*
 * chatterboxtts.h - Low-latency streaming Chatterbox text-to-speech client.
 *
 * - Sentences go into a queue and are synthesized one after another.
 * - Audio is raw PCM: signed 16-bit little-endian, mono, 16000 Hz (pcm 16000).
 * - Audio is delivered in blocks of CB_TTS_BLOCK_SIZE (4096) bytes
 *   (= 128 ms of audio). Every block carries a pointer to the sentence it
 *   belongs to, so you can drive subtitles from it.
 * - Streaming starts with the first bytes the server sends (HTTP chunked
 *   response); the connection is kept alive between sentences and is
 *   pre-warmed at creation to shave off connect/handshake latency.
 *
 * Dependencies: libcurl, pthreads, C11 (stdatomic).
 * Build:  gcc -std=c11 -O2 -pthread -c chatterboxtts.c
 *         link your program with: -lcurl -pthread
 *
 * Minimal usage:
 *
 *   CHATTERBOXTTSCONFIG cfg;
 *   CHATTERBOXTTS_CONFIGDEFAULTS(&cfg);
 *   cfg.base_url    = "http://localhost";
 *   cfg.language_id = "en";
 *   // cfg.api_key == NULL -> taken from env API_KEY
 *   CHATTERBOXTTS *tts = CHATTERBOXTTS_CREATE(&cfg);
 *
 *   CHATTERBOXTTS_SUBMIT(tts, "Hello there.", NULL);
 *   CHATTERBOXTTS_SUBMIT(tts, "This plays right after the first sentence.", NULL);
 *   CHATTERBOXTTS_CLOSEINPUT(tts);              // optional: lets read() end
 *
 *   CHATTERBOXTTSBLOCK blk;
 *   while (CHATTERBOXTTS_READ(tts, &blk, -1) == CB_TTS_OK) {
 *       if (blk.first) show_subtitle(blk.sentence->text);
 *       play_pcm(blk.data, blk.size);           // blk.size <= 4096
 *       if (blk.last && blk.status != CB_TTS_OK)
 *           fprintf(stderr, "TTS error: %s\n", blk.error_msg);
 *       CHATTERBOXTTS_BLOCKRELREASE(&blk);
 *   }
 *   CHATTERBOXTTS_DESTROY(tts);
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "commons.h"
#include "log.h"

#define CB_TTS_BLOCK_SIZE     4096
#define CB_TTS_SAMPLE_RATE    16000   /* Hz, mono, int16 little-endian */
#define CB_TTS_ERROR_MSG_LEN  160

typedef enum {
    CB_TTS_OK          = 0,   /* success / block returned                    */
    CB_TTS_TIMEOUT     = 1,   /* read(): nothing available                   */
    CB_TTS_CLOSED      = 2,   /* read(): input closed and all drained        */
    CB_TTS_ERR_INVALID = -1,
    CB_TTS_ERR_NOMEM   = -2,
    CB_TTS_ERR_NETWORK = -3,  /* curl / transport error                      */
    CB_TTS_ERR_HTTP    = -4,  /* server answered with non-200                */
    CB_TTS_ERR_STATE   = -5   /* e.g. submit after close_input()             */
} cb_tts_status_t;

/* A queued sentence. Reference counted internally; it stays valid for as long
 * as any block that points to it has not been released. Read-only. */
typedef struct cb_tts_sentence {
    uint64_t    id;        /* running id, starts at 0 */
    const char *text;      /* original sentence (UTF-8, NUL terminated) */
    size_t      text_len;
} cb_tts_sentence_t;

/* One output block. Always call CHATTERBOXTTS_BLOCKRELREASE() when done with it. */
typedef struct {
    uint8_t                   data[CB_TTS_BLOCK_SIZE]; /* PCM s16le mono 16 kHz */
    size_t                    size;       /* valid bytes in data. == 4096 except
                                             for the final block of a sentence,
                                             which may be shorter or even 0   */
    const cb_tts_sentence_t  *sentence;   /* the original sentence             */
    uint32_t                  index;      /* block number within the sentence  */
    bool                      first;      /* first block of this sentence      */
    bool                      last;       /* final block of this sentence      */
    cb_tts_status_t           status;     /* only meaningful if last: CB_TTS_OK
                                             or the error that ended the sentence */
    long                      http_status;/* only meaningful if last          */
    char                      error_msg[CB_TTS_ERROR_MSG_LEN]; /* if status != OK */
} CHATTERBOXTTSBLOCK;

typedef struct {
    const char *api_key;            /* NULL -> getenv("API_KEY")                  */
    const char *base_url;           /* default "http://localhost"                 */
    const char *language_id;        /* default "en" (e.g., "en", "nl")            */
    const char *voice_file;         /* optional path to WAV/audio for cloning     */
    int         sample_rate;        /* default CB_TTS_SAMPLE_RATE (16000)         */
    bool        prewarm;            /* open the connection at create (default true) */
    size_t      output_queue_blocks;/* max blocks buffered ahead (default 64 =
                                       ~8.2 s of audio). The downloader blocks
                                       (back-pressure) when this is full.        */
    long        connect_timeout_ms; /* default 5000                               */
} CHATTERBOXTTSCONFIG;

typedef struct chatterboxtts CHATTERBOXTTS;

/* Fill cfg with defaults. Always call this before editing a config. */
void CHATTERBOXTTS_CONFIGDEFAULTS(CHATTERBOXTTSCONFIG *cfg);

/* Create the client and start its worker thread. Returns NULL on failure
 * (missing api key, out of memory, curl init failure).
 * All strings in cfg are copied. */
CHATTERBOXTTS *CHATTERBOXTTS_CREATE(const CHATTERBOXTTSCONFIG *cfg);

/* Stop everything and free the client. Blocks that you still hold stay valid
 * until you release them. Safe to call while other threads are NOT using it. */
void CHATTERBOXTTS_DESTROY(CHATTERBOXTTS *tts);

/* Queue a sentence (text is copied). Thread-safe. Returns CB_TTS_OK, or
 * CB_TTS_ERR_STATE if the input was closed. out_id may be NULL. */
int CHATTERBOXTTS_SUBMIT(CHATTERBOXTTS *tts, const char *sentence, uint64_t *out_id);

/* Declare that no more sentences will be submitted. After the queue is fully
 * played out, CHATTERBOXTTS_READ() returns CB_TTS_CLOSED. */
void CHATTERBOXTTS_CLOSEINPUT(CHATTERBOXTTS *tts);

/* Barge-in: drop all queued sentences, drop all buffered audio and abort the
 * sentence currently downloading. New sentences can be submitted right away.
 * Blocks you already hold are unaffected. Thread-safe. */
void CHATTERBOXTTS_RESET(CHATTERBOXTTS *tts);

/* Cancel current and queued synthesis without resetting input_closed state. */
void CHATTERBOXTTS_CANCEL(CHATTERBOXTTS *tts);

/* Fetch the next audio block (copied into *out).
 * Strictly non-blocking: returns immediately with CB_TTS_OK, CB_TTS_TIMEOUT,
 * or CB_TTS_CLOSED.
 * On CB_TTS_OK you must call CHATTERBOXTTS_BLOCKRELREASE(out). Thread-safe. */
int CHATTERBOXTTS_READ(CHATTERBOXTTS *tts, CHATTERBOXTTSBLOCK *out, int timeout_ms);

/* Release the sentence reference held by a block. Idempotent. */
void CHATTERBOXTTS_BLOCKRELREASE(CHATTERBOXTTSBLOCK *blk);

const char *CHATTERBOXTTS_STRERROR(int status);
