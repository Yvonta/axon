#include "wssessionmanager.h"

WSSESSIONMANAGER *WSSESSIONMANAGER_CREATE()
{
  WSSESSIONMANAGER *v = malloc(sizeof(WSSESSIONMANAGER));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(WSSESSIONMANAGER));

  return v;
}

WSSESSION *WSSESSIONMANAGER_NEW(WSSESSIONMANAGER *v, struct lws *wsi)
{
  if(!wsi || !v)
  {
    return NULL;
  }

  for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
  {
    if(v->sessions[i] == NULL)
    {
	WSSESSION *session = WSSESSION_CREATE(wsi);
	if(!session)
	{
	  return NULL;
	}
	v->sessions[i] = session;
	return session;
    }
  }
  return NULL;
}

WSSESSION *WSSESSIONMANAGER_GET(WSSESSIONMANAGER *v, struct lws *wsi)
{
  if(!wsi || !v)
  {
    return NULL;
  }

  for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
  {
    if(v->sessions[i] != NULL)
    {
      if(v->sessions[i]->wsi == wsi)
      {
	  return v->sessions[i];
      }
    }
  }

  return NULL;
}

void WSSESSIONMANAGER_END(WSSESSIONMANAGER *v, struct lws *wsi)
{
  if(!wsi || !v)
  {
    return;
  }

  for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
  {
    if(v->sessions[i] != NULL)
    {
      if(v->sessions[i]->wsi == wsi)
      {
	  WSSESSION_DESTROY(v->sessions[i]);
	  v->sessions[i] = NULL;
	  return;
      }
    }
  }

  return;
}

int WSSESSIONMANAGER_COUNT(WSSESSIONMANAGER *v)
{
  if(!v)
  {
    return 0;
  }

  int count = 0;
  for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
  {
    if(v->sessions[i] != NULL)
    {
      count++;
    }
  }
  return count;
}


void WSSESSIONMANAGER_DESTROY(WSSESSIONMANAGER *v)
{
  if(v)
  {

    for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
    {
      if(v->sessions[i] != NULL)
      {
	 WSSESSION_DESTROY(v->sessions[i]);
         v->sessions[i] = NULL;
      }
    }

    free(v);
  }
}
