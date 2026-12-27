#pragma once

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <libwebsockets.h>

#include "config.h"
#include "commons.h"
#include "linkedlist.h"
#include "log.h"

#define BUSPACKAGE_FIXED 0xDEADBEEF
#define BUSPACKAGE_VERSION 1
#define BUSPACKAGE_MAXPAYLOAD 4096

/* Shared package types (Aura's BUSPACKAGEMT, extended with the
   types the 2026-12-14 design decided: bye = 6, control
   messages with JSON payloads from 7 on). Shared byte-for-byte
   with Aura, EgoLink and Brains; do not renumber. */
typedef enum {
    BUSPACKAGEMT_NONE = 0,
    BUSPACKAGEMT_CHAT = 1,
    BUSPACKAGEMT_PCM = 2,
    BUSPACKAGEMT_ENDSTREAM = 3,
    BUSPACKAGEMT_MOVEMENT = 4,
    BUSPACKAGEMT_HELLO = 5,
    BUSPACKAGEMT_BYE = 6,
    BUSPACKAGEMT_WELCOME = 7,
    BUSPACKAGEMT_ERROR = 8,
    BUSPACKAGEMT_PRESENCE = 9,
    BUSPACKAGEMT_SPEAKING = 10,
    BUSPACKAGEMT_STATE = 11,
    BUSPACKAGEMT_PING = 12,
    BUSPACKAGEMT_PONG = 13,
    BUSPACKAGEMT_RECORDING = 14
} BUSPACKAGEMT;

typedef struct __attribute__((packed)) buspackage {
    uint32_t fixed;         // Offset 0
    uint16_t version;       // Offset 4
    uint16_t type;          // Offset 6
    uint32_t serial;        // Offset 8
    uint32_t payloadlen;    // Offset 12
    uint8_t  payload[4096]; // Offset 16
} BUSPACKAGE;

/* Type 5, client -> server: exactly 256 bytes. The field Aura
   still calls creatureid[128] is userid here (rename decided
   2026-12-13); it is the login token for a user/clone row
   within the maintainer's app, never a session id. */
typedef struct __attribute__((packed)) buspackagehello {
    uint8_t apikey[128];
    uint8_t userid[128];
} BUSPACKAGEHELLO;

/* Type 4, client -> server: movement intent ("go left 1,
   top 1") - a desired steering input, never a position. */
typedef struct __attribute__((packed)) buspackagemoveinput {
    float inputx;      /* strafe intent, -1..1 (left/right)   */
    float inputz;      /* forward intent, -1..1 (top/bottom)  */
    float heading;     /* desired facing, radians             */
    uint8_t state;     /* requested state: idle/walk/run/sit  */
    uint8_t reserved[3];
} BUSPACKAGEMOVEINPUT;

/* Movement intent flags, carried in
   BUSPACKAGEMOVEINPUT.reserved[0]. JUMP is set only in
   the intent that follows the jump key going down (the
   Subworlds client latches the keypress and sets it in
   the next intent it sends). Senders that predate the
   flag zero reserved, so their participants simply never
   jump; receivers that predate it ignore the byte. The
   remaining reserved bits and bytes stay zero. */
#define BUSPACKAGEINPUTFLAG_JUMP 0x01

/* Type 4, server -> client: one participant in a nearby update. */
typedef struct __attribute__((packed)) buspackagemovestate {
    uint32_t participant; /* participant id in the reality */
    float px, py, pz;  /* position, meters                    */
    float heading;     /* facing direction, radians           */
    float speed;       /* current speed, m/s                  */
    float acceleration;/* current acceleration, m/s^2         */
    uint8_t state;     /* animation / player-or-clone state   */
    uint8_t room;      /* room index, 0 = outdoors/no room    */
    uint16_t reserved;
} BUSPACKAGEMOVESTATE;

/* Animation / participant states carried in the movement
   structs (requested by the participant, integrated/relayed
   by Axon, never decided by Axon). */
#define BUSPACKAGESTATE_IDLE 0
#define BUSPACKAGESTATE_WALK 1
#define BUSPACKAGESTATE_RUN 2
#define BUSPACKAGESTATE_SIT 3

/* Fixed sub-header at the start of server -> client PCM and
   chat payloads, so receivers know who is speaking and can
   order/jitter-buffer per speaker (design section 10). */
typedef struct __attribute__((packed)) buspackagespeakerheader {
    uint32_t participant; /* speaker participant id */
    uint32_t sequence;    /* per-speaker sequence   */
} BUSPACKAGESPEAKERHEADER;

BOOL BUSPACKAGE_TEST(BUSPACKAGE *bp);
BUSPACKAGE *BUSPACKAGE_CREATE();
void BUSPACKAGE_DESTROY(BUSPACKAGE *v);
void BUSPACKAGE_INIT(BUSPACKAGE *v, uint16_t type, uint32_t serial, const void *payload, uint32_t payloadlen);
/* Full server-side validation of one received package.
   Returns TRUE when the package may be dispatched. */
BOOL BUSPACKAGE_VALIDATE(BUSPACKAGE *bp);
