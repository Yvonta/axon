#pragma once

#include <stddef.h>
#include <string.h>
#include <stdlib.h>


#include "buspackage.h"

typedef struct {
    BUSPACKAGE *buffer;
    size_t sizesamples; // Totaal aantal packages in de buffer
    size_t writeptr;
    size_t readptr;
    int channels;
} PACKAGERING;

PACKAGERING *PACKAGERING_CREATE(BUSPACKAGE *storage, size_t sizesamples);
void PACKAGERING_DESTROY(PACKAGERING *rb);

// Hoeveel packages zijn er beschikbaar om te lezen?
size_t PACKAGERING_AVAILABLEREAD(PACKAGERING *rb);

// Hoeveel ruimte (packages) is er nog vrij om te schrijven?
size_t PACKAGERING_AVAILABLEWRITE(PACKAGERING *rb);

// Schrijf een package naar de buffer. Retourneert aantal geschreven packages.
size_t PACKAGERING_WRITE(PACKAGERING *rb, BUSPACKAGE *data);

// Lees een package uit de buffer. Retourneert aantal gelezen packages.
size_t PACKAGERING_READ(PACKAGERING *rb, BUSPACKAGE *data);

// Verwijder het oudste package van het gegeven type. TRUE als er een weg was.
BOOL PACKAGERING_DROPOLDEST(PACKAGERING *rb, uint16_t type);
