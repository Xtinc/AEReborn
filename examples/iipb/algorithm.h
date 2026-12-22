#ifndef IIPB_ALGORITHM_H
#define IIPB_ALGORITHM_H

#include "aereborn.h"

#define DSP_NAME "aec"

enum
{
    SAMPLE_RATE_HZ        = 48000,
    ENGINE_PERIOD_MS      = 10,
    DSP_PERIOD_MULTIPLIER = 3,
    DSP_PERIOD_MS         = ENGINE_PERIOD_MS * DSP_PERIOD_MULTIPLIER,

    USB_CHANNELS        = 6,
    REF_CHANNELS        = 2,
    DSP_INPUT_CHANNELS  = USB_CHANNELS + REF_CHANNELS,
    DSP_OUTPUT_CHANNELS = 1,
    DSP_FORMAT          = AE_S16LE
};

struct algorithm
{
    void *handle;
};

ae_status algorithm_create(ae_center *audio, struct algorithm *algo, ae_node *out);
void algorithm_close(struct algorithm *algo);

#endif
