#ifndef IIPB_ALGORITHM_H
#define IIPB_ALGORITHM_H

#include "aereborn.h"

#define DSP_NAME "aec"

enum
{
    RATE = 48000,
    PERIOD_MS = 10,
    USB_CHANNELS = 6,
    REF_CHANNELS = 2,
    DSP_INPUT_CHANNELS = USB_CHANNELS + REF_CHANNELS,
    DSP_OUTPUT_CHANNELS = 1,
    DSP_FORMAT = AE_S16LE
};

struct algorithm
{
    void *handle;
};

ae_status algorithm_create(ae_center *audio, struct algorithm *algo, ae_node *out);
void algorithm_close(struct algorithm *algo);

#endif
