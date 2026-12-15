#include "buspackage.h"

#include <math.h>

BOOL BUSPACKAGE_TEST(BUSPACKAGE *bp)
{
  if(!bp)
  {
    return FALSE;
  }

  if (bp->fixed == BUSPACKAGE_FIXED)
  {
    return TRUE;
  }

  return FALSE;
}

BUSPACKAGE *BUSPACKAGE_CREATE()
{
  BUSPACKAGE *v = malloc(sizeof(BUSPACKAGE));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(BUSPACKAGE));
  v->fixed = BUSPACKAGE_FIXED;
  v->version = BUSPACKAGE_VERSION;
  return v;
}

void BUSPACKAGE_DESTROY(BUSPACKAGE *v)
{
  if(v)
  {
    free(v);
  }
}

void BUSPACKAGE_INIT(BUSPACKAGE *v, uint16_t type, uint32_t serial, const void *payload, uint32_t payloadlen)
{
  if(!v)
  {
    return;
  }

  memset(v, 0, sizeof(BUSPACKAGE));
  v->fixed = BUSPACKAGE_FIXED;
  v->version = BUSPACKAGE_VERSION;
  v->type = type;
  v->serial = serial;

  if(payload && payloadlen > 0)
  {
    if(payloadlen > BUSPACKAGE_MAXPAYLOAD)
    {
      payloadlen = BUSPACKAGE_MAXPAYLOAD;
    }
    memcpy(v->payload, payload, payloadlen);
    v->payloadlen = payloadlen;
  }
}

BOOL BUSPACKAGE_VALIDATE(BUSPACKAGE *bp)
{
  if(!bp)
  {
    return FALSE;
  }

  if(bp->fixed != BUSPACKAGE_FIXED)
  {
    return FALSE;
  }

  /* Accept the current and the previous protocol version. */
  if(bp->version > BUSPACKAGE_VERSION)
  {
    return FALSE;
  }

  if(bp->payloadlen > BUSPACKAGE_MAXPAYLOAD)
  {
    return FALSE;
  }

  switch(bp->type)
  {
    case BUSPACKAGEMT_CHAT:
      /* Text: bounded, no NUL bytes inside (valid UTF-8 is
         checked by the chat handler, which owns the text). */
      if(bp->payloadlen == 0)
      {
        return FALSE;
      }
      if(memchr(bp->payload, '\0', bp->payloadlen) != NULL)
      {
        return FALSE;
      }
      break;

    case BUSPACKAGEMT_PCM:
      /* PCM 16000 s16le: whole samples only, 20-40 ms chunks
         are the norm; accept up to the payload maximum. */
      if(bp->payloadlen == 0 || (bp->payloadlen % 2) != 0)
      {
        return FALSE;
      }
      break;

    case BUSPACKAGEMT_ENDSTREAM:
      if(bp->payloadlen != 0)
      {
        return FALSE;
      }
      break;

    case BUSPACKAGEMT_MOVEMENT:
      if(bp->payloadlen != sizeof(BUSPACKAGEMOVEINPUT))
      {
        return FALSE;
      }
      {
        BUSPACKAGEMOVEINPUT input;
        memcpy(&input, bp->payload, sizeof(input));
        if(!isfinite(input.inputx) || !isfinite(input.inputz) || !isfinite(input.heading))
        {
          return FALSE;
        }
      }
      break;

    case BUSPACKAGEMT_HELLO:
      if(bp->payloadlen != sizeof(BUSPACKAGEHELLO))
      {
        return FALSE;
      }
      break;

    case BUSPACKAGEMT_BYE:
      if(bp->payloadlen != 0)
      {
        return FALSE;
      }
      break;

    case BUSPACKAGEMT_PING:
      if(bp->payloadlen != 0)
      {
        return FALSE;
      }
      break;

    default:
      /* Unknown or server-only type from a client. */
      return FALSE;
  }

  return TRUE;
}
