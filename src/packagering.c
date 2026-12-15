#include "packagering.h"

PACKAGERING *PACKAGERING_CREATE(BUSPACKAGE *storage, size_t sizesamples) {
    PACKAGERING *v = malloc(sizeof(PACKAGERING));
    if(!v)
    {
      return NULL;
    }
    memset(v, 0, sizeof(PACKAGERING));
    v->buffer = storage;
    v->sizesamples = sizesamples;
    v->channels = 1;
    v->writeptr = 0;
    v->readptr = 0;
    if(v->buffer)
    {
       memset(v->buffer, 0, sizesamples * sizeof(BUSPACKAGE));
    }
    return v;
}

void PACKAGERING_DESTROY(PACKAGERING *v)
{
    if(!v)
    {
      return;
    }
    v->writeptr = 0;
    v->readptr = 0;
    free(v);
}

size_t PACKAGERING_AVAILABLEREAD(PACKAGERING *v)
{
    if(v->writeptr >= v->readptr)
    {
        return v->writeptr - v->readptr;
    }
    return v->sizesamples - (v->readptr - v->writeptr);
}

size_t PACKAGERING_AVAILABLEWRITE(PACKAGERING *v)
{
    // We laten altijd 1 package leeg om read/write pointer onderscheid te maken
    return v->sizesamples - PACKAGERING_AVAILABLEREAD(v) - 1;
}

size_t PACKAGERING_WRITE(PACKAGERING *v, BUSPACKAGE *data)
{
    int numsamples = 1;
    size_t available = PACKAGERING_AVAILABLEWRITE(v);
    if(numsamples > (int)available)
    {
      numsamples = (int)available;
    }
    for(size_t i = 0; i < (size_t)numsamples; i++)
    {
        v->buffer[v->writeptr] = data[i];
        v->writeptr = (v->writeptr + 1) % v->sizesamples;
    }
    return (size_t)numsamples;
}

size_t PACKAGERING_READ(PACKAGERING *v, BUSPACKAGE *data)
{
    int numsamples = 1;
    size_t available = PACKAGERING_AVAILABLEREAD(v);
    if(numsamples > (int)available)
    {
      numsamples = (int)available;
    }
    for(size_t i = 0; i < (size_t)numsamples; i++)
    {
        data[i] = v->buffer[v->readptr];
        v->readptr = (v->readptr + 1) % v->sizesamples;
    }
    return (size_t)numsamples;
}

BOOL PACKAGERING_DROPOLDEST(PACKAGERING *v, uint16_t type)
{
    if(!v)
    {
      return FALSE;
    }

    /* Read-and-discard until the oldest package of this type is
       gone. Packages before it (older, other types) go back in
       front order by rotating through a small stack: the ring
       is small (send queue), so a linear pass is fine. */
    size_t available = PACKAGERING_AVAILABLEREAD(v);
    if(available == 0)
    {
      return FALSE;
    }

    BUSPACKAGE hold[4];
    size_t held = 0;
    BOOL dropped = FALSE;

    for(size_t i = 0; i < available; i++)
    {
        BUSPACKAGE bp;
        PACKAGERING_READ(v, &bp);
        if(!dropped && bp.type == type)
        {
            dropped = TRUE;
            continue;
        }
        if(held < 4)
        {
            hold[held++] = bp;
        }
        else
        {
            /* More than 4 packages ahead of the dropped one:
               put the stack back first, then this one. */
            for(size_t j = 0; j < held; j++)
            {
                PACKAGERING_WRITE(v, &hold[j]);
            }
            held = 0;
            PACKAGERING_WRITE(v, &bp);
        }
    }
    for(size_t j = 0; j < held; j++)
    {
        PACKAGERING_WRITE(v, &hold[j]);
    }

    return dropped;
}
