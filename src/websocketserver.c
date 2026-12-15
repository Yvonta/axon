#include "websocketserver.h"

static WEBSOCKETSERVER *websocketservertick = NULL;
static void WEBSOCKETSERVER_TICKSUL(lws_sorted_usec_list_t *sul);

// Callback-functie die alle WebSocket-events afhandelt
static int WEBSOCKETSERVER_CALLBACK(struct lws *wsi, enum lws_callback_reasons reason,
                                   void *user, void *in, size_t len)
{
    struct lws_context *context = lws_get_context(wsi);
    WEBSOCKETSERVER *v = (WEBSOCKETSERVER *)lws_context_user(context);

    (void)user;

    switch (reason)
    {
        case LWS_CALLBACK_ESTABLISHED:
        {
          E("New client connected!");
          WSSESSIONMANAGER_NEW(v->sm, wsi);
        } break;
        case LWS_CALLBACK_RECEIVE:
        {
            WSSESSION *session = WSSESSIONMANAGER_GET(v->sm, wsi);
            if (!session)
            {
                break;
            }

            const unsigned char *src = (const unsigned char *)in;
            size_t remaining = len;

            while (remaining > 0)
            {
                size_t space = sizeof(BUSPACKAGE) - (size_t)session->receivedbytes;
                if (space == 0)
                {
                    session->receivedbytes = 0;
                    space = sizeof(BUSPACKAGE);
                }

                size_t take = (remaining < space) ? remaining : space;
                memcpy(((unsigned char *)&session->bp) + session->receivedbytes, src, take);
                session->receivedbytes += (int)take;
                src += take;
                remaining -= take;

                if (session->receivedbytes == (int)sizeof(BUSPACKAGE))
                {
                    if (!BUSPACKAGE_TEST(&session->bp))
                    {
                        unsigned char *buf = (unsigned char *)&session->bp;
                        int found_offset = -1;

                        for (size_t off = 1; off + sizeof(uint32_t) <= sizeof(BUSPACKAGE); off++)
                        {
                            uint32_t candidate;
                            memcpy(&candidate, buf + off, sizeof(uint32_t));
                            if (candidate == 0xDEADBEEF)
                            {
                                found_offset = (int)off;
                                break;
                            }
                        }

                        if (found_offset > 0)
                        {
                            size_t keep = sizeof(BUSPACKAGE) - (size_t)found_offset;
                            memmove(buf, buf + found_offset, keep);
                            session->receivedbytes = (int)keep;
                        }
                        else
                        {
                            session->receivedbytes = 0;
                        }
                        continue;
                    }

                    if (v && v->funptr)
                    {
                        v->funptr(session, wsi, &session->bp);
                    }
                    session->receivedbytes = 0;
                }
            }
        } break;
        case LWS_CALLBACK_CLOSED:
        {
          E("Client disconnected.");
          WSSESSION *session = WSSESSIONMANAGER_GET(v->sm, wsi);
          if(session && v->closedfunptr)
          {
            /* The app cleans up reality/speech state first;
               the session itself is destroyed after. */
            v->closedfunptr(session);
          }
          WSSESSIONMANAGER_END(v->sm, wsi);
          break;
        }

        case LWS_CALLBACK_SERVER_WRITEABLE:
        {   if(!v)
            {
              break;
            }

            WSSESSION *session = WSSESSIONMANAGER_GET(v->sm, wsi);
            if(!session)
            {
              break;
            }

            size_t available = PACKAGERING_AVAILABLEREAD(session->rb);
            if(available > 0)
            {
               BUSPACKAGE bp;
               PACKAGERING_READ(session->rb, &bp);
               if(WEBSOCKETSERVER_SEND(wsi, &bp) < 0)
               {
                  return -1; // Verbinding sluiten bij schrijffout
               }

               available = PACKAGERING_AVAILABLEREAD(session->rb);
               if(available > 0)
               {
                 lws_callback_on_writable(wsi);
               }
            }

            if(available == 0 && session->closeafterflush)
            {
               return -1; // Fout is verstuurd, nu netjes sluiten
            }
         } break;

        default:
            break;
    }

    return 0;
}

// Definieer de protocollen die de server ondersteunt
static struct lws_protocols protocols[] = {
    {
        "persona-protocol",       // Naam van het WebSocket sub-protocol
        WEBSOCKETSERVER_CALLBACK,    // De callback-functie hiervoor
        sizeof(BUSPACKAGE),       // Grootte van optionele per-session data
        sizeof(BUSPACKAGE),                       // Maximale pakketgrootte / ontvangstbuffer
        0, NULL, 0
    },
    { NULL, NULL, 0, 0, 0, NULL, 0 } /* Einde van de lijst (terminator) */
};

WEBSOCKETSERVER *WEBSOCKETSERVER_CREATE(int port, const char *certpath, const char *keypath, void (*funptr)(WSSESSION *session, struct lws *wsi, BUSPACKAGE *bp), void (*closedfunptr)(WSSESSION *session))
{
    WEBSOCKETSERVER *v = malloc(sizeof(WEBSOCKETSERVER));
    if (!v)
    {
      return NULL; // Safety check
    }
    memset(v, 0, sizeof(WEBSOCKETSERVER));

    v->sm = WSSESSIONMANAGER_CREATE();
    v->funptr = funptr;
    v->closedfunptr = closedfunptr;

    struct lws_context_creation_info info;

    // Initialiseer de context configuratie
    memset(&info, 0, sizeof(info));
    info.port = port;
    info.protocols = protocols;
    info.gid = -1;
    info.uid = -1;
    info.user = v;

    // --- CERTIFICATES FROM THE CONFIG (certpath/keypath) ---
    const char *cert_path = certpath ? certpath : "";
    const char *key_path = keypath ? keypath : "";

    if (cert_path[0] && key_path[0])
    {
        info.ssl_cert_filepath = cert_path;
        info.ssl_private_key_filepath = key_path;

        // This option tells libwebsockets to initialize its SSL/TLS engine
        info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;

        E("[WSS] Launching securely using certpath/keypath from config.");
    }
    else
    {
        E("No certpath/keypath set in config. Falling back to unsecure WS (dev only).");
    }
    // ----------------------------------------------------

    // Maak de libwebsockets context aan
    v->context = lws_create_context(&info);
    if (!v->context)
    {
        E("Initialisatie van libwebsockets context mislukt");
        WSSESSIONMANAGER_DESTROY(v->sm);
        free(v);
        return NULL;
    }

    websocketservertick = v;
    lws_sul_schedule(v->context, 0, &v->sul, WEBSOCKETSERVER_TICKSUL, 50000);

    return v;
}

void WEBSOCKETSERVER_DESTROY(WEBSOCKETSERVER *v)
{
  // Ruim netjes op
  if(v)
  {
  	if(v->sm)
  	{
  	  WSSESSIONMANAGER_DESTROY(v->sm);
  	  v->sm = NULL;
  	}
  	lws_sul_cancel(&v->sul);
  	websocketservertick = NULL;
  	lws_context_destroy(v->context);

  	free(v);
  }
}

/* A periodic scheduled event (sul) keeps lws_service waking
   on a steady cadence even while every connected client is
   idle: with this libwebsockets build the service poll
   otherwise sleeps until the next socket event, which would
   stall the app-level completion queues (API and speech
   results) behind client traffic. The callback only re-arms
   itself; all real work stays in the main loop. */
static void WEBSOCKETSERVER_TICKSUL(lws_sorted_usec_list_t *sul)
{
  (void)sul;
  WEBSOCKETSERVER *v = websocketservertick;
  if(v && v->context)
  {
    lws_sul_schedule(v->context, 0, &v->sul, WEBSOCKETSERVER_TICKSUL, 50000);
  }
}

void WEBSOCKETSERVER_TICK(WEBSOCKETSERVER *v)
{
  lws_service(v->context, 10);
}

int WEBSOCKETSERVER_SEND(struct lws *wsi, BUSPACKAGE *bp)
{
    if (!wsi || !bp) return -1;

    // 1. Maak een buffer aan met ruimte voor LWS_PRE headers + onze BUSPACKAGE
    unsigned char send_buf[LWS_PRE + sizeof(BUSPACKAGE)];

    // 2. Kopieer het pakket direct ná de LWS_PRE ruimte in de buffer
    memcpy(&send_buf[LWS_PRE], bp, sizeof(BUSPACKAGE));

    // 3. Stuur het weg als een binair WebSocket-pakket
    int n = lws_write(wsi, &send_buf[LWS_PRE], sizeof(BUSPACKAGE), LWS_WRITE_BINARY);

    if (n < 0) {
        E("Fout bij het verzenden van pakket via WebSocket!");
        return -1;
    }

    return n; // Geeft het aantal verzonden bytes terug
}

BOOL WEBSOCKETSERVER_QUEUE(WEBSOCKETSERVER *v, WSSESSION *session, BUSPACKAGE *bp)
{
    if (!v || !session || !bp) return FALSE;

    if(!WSSESSION_QUEUE(session, bp))
    {
      return FALSE;
    }

    lws_callback_on_writable(session->wsi);
    return TRUE;
}
