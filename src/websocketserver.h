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
#include "log.h"
#include "buspackage.h"
#include "wssessionmanager.h"
#include "packagering.h"



typedef struct
{
    struct lws_context *context;
    void (*funptr)(WSSESSION *session, struct lws *wsi, BUSPACKAGE *bp);
    void (*closedfunptr)(WSSESSION *session);
    WSSESSIONMANAGER *sm;
    lws_sorted_usec_list_t sul;
} WEBSOCKETSERVER;

WEBSOCKETSERVER *WEBSOCKETSERVER_CREATE(int port, const char *certpath, const char *keypath, void (*funptr)(WSSESSION *session, struct lws *wsi, BUSPACKAGE *bp), void (*closedfunptr)(WSSESSION *session));
void WEBSOCKETSERVER_DESTROY(WEBSOCKETSERVER *v);
void WEBSOCKETSERVER_TICK(WEBSOCKETSERVER *v);
int WEBSOCKETSERVER_SEND(struct lws *wsi, BUSPACKAGE *bp);
/* Queue a package on a session's send ring and ask for a
   writable callback. All sends are hearing-set addressed;
   there is deliberately no send-to-all anymore. */
BOOL WEBSOCKETSERVER_QUEUE(WEBSOCKETSERVER *v, WSSESSION *session, BUSPACKAGE *bp);
