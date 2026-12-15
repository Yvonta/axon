#include "config.h"
#include "app.h"
#include "websocketserver.h"

static BOOL loop = TRUE;
static APP *app = NULL;
static WEBSOCKETSERVER *ws = NULL;

int logfun(char *msg)
{
  struct timespec ts;

  clock_gettime(CLOCK_REALTIME, &ts);

  struct tm *tminfo = localtime(&ts.tv_sec);

  char timebuf[32];
  strftime(timebuf, sizeof(timebuf), "[%Y-%m-%d %H:%M:%S", tminfo);

  int subsec = (int)(ts.tv_nsec / 100000);

  printf("%s:%04d] ", timebuf, subsec);
  printf("%s\n", msg);
  fflush(stdout);
  return 0;
}

static void siginthandler(int sig)
{
  (void)sig;
  loop = FALSE;
}

void newdata(WSSESSION *session, struct lws *wsi, BUSPACKAGE *bp)
{
  (void)wsi;
  APP_DATA(app, ws, session, bp);
}

void closed(WSSESSION *session)
{
  APP_CLOSED(app, session);
}

static const char *MAIN_CONFIGPATH(int argc, char **argv)
{
  for(int i = 1; i + 1 < argc; i++)
  {
    if(strcmp(argv[i], "--config") == 0)
    {
      return argv[i + 1];
    }
  }
  const char *envpath = getenv("AXON_CONFIG");
  if(envpath && envpath[0])
  {
    return envpath;
  }
  return "axon.conf";
}

int main(int argc, char **argv)
{
  LOG_CREATE(FALSE, FALSE, FALSE, logfun);

  CONFIG *config = CONFIG_CREATE(MAIN_CONFIGPATH(argc, argv));

  int port = config->port;
  if(port <= 0 || port > 65535)
  {
    port = 8079;
  }

  BOOL subtitles = FALSE;
  if(config->subtitles == 1)
  {
    subtitles = TRUE;
  }

  app = APP_CREATE(config->apibaseurl, config->cortexbaseurl, config->cortexapikey, config->sttlanguage, subtitles);
  if(!app)
  {
    E("ERROR: Creating app failed!");
    CONFIG_DESTROY(config);
    LOG_DESTROY();
    return 1;
  }

  ws = WEBSOCKETSERVER_CREATE(port, config->certpath, config->keypath, newdata, closed);
  if(!ws)
  {
    E("ERROR: Creating websocket server failed!");
    APP_DESTROY(app);
    CONFIG_DESTROY(config);
    LOG_DESTROY();
    return 1;
  }

  // Vang Ctrl+C af
  signal(SIGINT, siginthandler);
  signal(SIGTERM, siginthandler);

  E("Axon listening on port %d", port);

  while(loop)
  {
    APP_TICK(app, ws);
    WEBSOCKETSERVER_TICK(ws);
  }

  WEBSOCKETSERVER_DESTROY(ws);
  ws = NULL;

  APP_DESTROY(app);
  app = NULL;

  CONFIG_DESTROY(config);

  LOG_DESTROY();
  return 0;
}
