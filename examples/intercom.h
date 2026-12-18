#ifndef AEREBORN_INTERCOM_H
#define AEREBORN_INTERCOM_H

#include "example.h"
#include <stdlib.h>
#include <string.h>

static int parse_port(const char *text)
{
    if (!*text || strspn(text, "0123456789") != strlen(text))
        return -1;
    const unsigned long value = strtoul(text, NULL, 10);
    return value > UINT16_MAX ? -1 : (int)value;
}

static ae_status open_intercom(ae_center **audio, const char *ip, uint16_t *port)
{
    const ae_status status = ae_create(NULL, 0, 0, audio);
    return status == AE_OK ? ae_configure_network(*audio, ip, *port, port) : status;
}

#endif
