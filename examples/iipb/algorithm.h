#ifndef IIPB_ALGORITHM_H
#define IIPB_ALGORITHM_H

#include "aereborn.h"
#include <stdio.h>

#define DSP_NAME "aec"

enum
{
    RATE = 48000,
    PERIOD_MS = 10,
    USB_CHANNELS = 6,
    REF_CHANNELS = 2,
    DSP_INPUT_CHANNELS = USB_CHANNELS + REF_CHANNELS
};

/* Zero-initialize before creation. Keep alive until ae_destroy() returns. */
struct algorithm
{
    FILE *pcm;
    bool recording_started;
};

ae_status algorithm_create(ae_center *audio, struct algorithm *algo, ae_node *out);
void algorithm_close(struct algorithm *algo);

#endif
