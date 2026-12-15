#include "wssession.h"

WSSESSION *WSSESSION_CREATE(struct lws *wsi)
{
  WSSESSION *v = malloc(sizeof(WSSESSION));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(WSSESSION));
  v->wsi = wsi;
  v->roomindex = -1;

  v->storage = malloc(RB_FRAMES * sizeof(BUSPACKAGE));
  if(!v->storage)
  {
    free(v);
    return NULL;
  }
  v->rb = PACKAGERING_CREATE(v->storage, RB_FRAMES);
  if(!v->rb)
  {
    free(v->storage);
    free(v);
    return NULL;
  }
  return v;
}

void WSSESSION_DESTROY(WSSESSION *v)
{
  if(v)
  {
    /* Credentials never outlive the session (design 11). */
    memset(v->apikey, 0, sizeof(v->apikey));
    memset(v->userid, 0, sizeof(v->userid));
    memset(v->sessionid, 0, sizeof(v->sessionid));

    if(v->rb)
    {
      PACKAGERING_DESTROY(v->rb);
      v->rb = NULL;
    }
    if(v->storage)
    {
      free(v->storage);
      v->storage = NULL;
    }
    free(v);
  }
}

BOOL WSSESSION_QUEUE(WSSESSION *v, BUSPACKAGE *bp)
{
  if(!v || !bp)
  {
    return FALSE;
  }

  if(PACKAGERING_WRITE(v->rb, bp) > 0)
  {
    return TRUE;
  }

  /* Ring full: drop the oldest movement update first, then
     the oldest voice package (design 7.4 backpressure). */
  if(PACKAGERING_DROPOLDEST(v->rb, BUSPACKAGEMT_MOVEMENT))
  {
    return PACKAGERING_WRITE(v->rb, bp) > 0;
  }
  if(PACKAGERING_DROPOLDEST(v->rb, BUSPACKAGEMT_PCM))
  {
    return PACKAGERING_WRITE(v->rb, bp) > 0;
  }

  return FALSE;
}

BOOL WSSESSION_ISCLONE(WSSESSION *v)
{
  if(!v)
  {
    return FALSE;
  }

  return strcmp(v->type, "clone") == 0;
}
