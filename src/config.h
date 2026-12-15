#pragma once

/*
 * config - runtime configuration for Axon.
 *
 * Loaded the same way as the Yvonta API's config: built-in
 * defaults first, then a simple key=value file (see
 * axon.conf.example), then overridden by environment variables
 * of the same name in capitals with an AXON_ prefix
 * (AXON_PORT, AXON_APIBASEURL, ...). No secrets live in code,
 * and Axon holds no API keys of its own: the apikey arrives
 * per connection in the hello package and is forwarded to
 * the Yvonta API.
 */

typedef struct {
    int port;
    char apibaseurl[512];
    char cortexbaseurl[512];
    char cortexapikey[512];  /* Cortex "API-Key" header value; empty = send none */
    char sttlanguage[16];    /* language told to Cortex STT; empty = Whisper auto-detect */
    int subtitles;           /* 1: transcribe for subtitles too */
    char certpath[512];
    char keypath[512];
} CONFIG;

/* Reads the file at path (may be NULL or missing), then the
 * environment, then fills defaults. Always returns a config. */
CONFIG *CONFIG_CREATE(const char *path);
void CONFIG_DESTROY(CONFIG *v);
