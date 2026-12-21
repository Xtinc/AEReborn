#ifndef BOARD_AUDIO_EXAMPLE_H
#define BOARD_AUDIO_EXAMPLE_H

#include "aereborn.h"
#include <stdio.h>

/* SDK functions propagate failures. Only the example programs print them. */
#define AE_TRY(call)           \
    do                         \
    {                          \
        status = (call);       \
        if (status != AE_OK)   \
            goto cleanup;      \
    } while (0)

static inline ae_status report_failure(ae_status result, const char *call)
{
    if (result != AE_OK)
        fprintf(stderr, "%s: %s\n", call, ae_strerror(result));
    return result;
}

#define AE_CHECK(call) AE_TRY(report_failure((call), #call))

#endif
