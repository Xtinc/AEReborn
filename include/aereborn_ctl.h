#ifndef AEREBORN_CTL_H
#define AEREBORN_CTL_H

#include "aereborn.h"

/* AEReborn C11 remote control SDK. Link against aereborn::ctl.
 * Connects exclusively over local loopback (127.0.0.1) to a running AudioCenter.
 * Control calls are thread-safe per client instance and serialize on one connection.
 * The timeout applies to I/O after acquiring the client lock.
 * Strings are NUL-terminated and borrowed for the duration of the call. */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ae_ctl ae_ctl;

/* Construct an ae_node handle from a 48-bit node ID and zero-based port index.
 * Returns 0 if node_id is 0 or exceeds 48 bits; out-of-range ports saturate to 0xFFFF. */
static inline ae_node ae_node_make(uint64_t node_id, size_t port_index)
{
    if (node_id == 0 || node_id > 0xFFFFFFFFFFFFULL)
        return 0;
    return ae_port(node_id << 16, port_index);
}

/* Return a static message with program lifetime (standalone symbol in aereborn::ctl). */
const char *ae_ctl_strerror(ae_status status);

/* Create and destroy a disconnected loopback control client. Passing NULL to destroy is safe. */
ae_status ae_ctl_create(ae_ctl **out);
void ae_ctl_destroy(ae_ctl *ctl);

/* Connect to 127.0.0.1:port, replacing any existing connection.
 * Pass 0 for timeout_ms to use the default 5000 ms timeout. */
ae_status ae_ctl_connect(ae_ctl *ctl, uint16_t port, uint32_t timeout_ms);
void ae_ctl_disconnect(ae_ctl *ctl);
bool ae_ctl_connected(const ae_ctl *ctl);
uint16_t ae_ctl_port(const ae_ctl *ctl);

/* Resolve an exact UTF-8 name. AE_DUPLICATE means multiple matches. Only writes out on success. */
ae_status ae_ctl_find_node(ae_ctl *ctl, const char *name, ae_node *out);

/* Live runtime controls */
ae_status ae_ctl_set_gain(ae_ctl *ctl, ae_node matrix, float gain);
ae_status ae_ctl_set_imute(ae_ctl *ctl, ae_node input, bool muted);
ae_status ae_ctl_set_omute(ae_ctl *ctl, ae_node output, bool muted);

/* NULL or empty addresses are wildcards. The sender token is always exact. */
ae_status ae_ctl_set_net_muted(ae_ctl *ctl, ae_node receiver, const char *session_ip,
                               const char *gateway_ip, uint8_t send_token, bool muted);

ae_status ae_ctl_add_net_destination(ae_ctl *ctl, ae_node sender, const char *ip,
                                     uint16_t port, uint8_t recv_token);
ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, ae_node sender, const char *ip,
                                        uint16_t port, uint8_t recv_token);
ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, ae_node sender);

/* Copy the detail message from the most recent failed call into buffer (NUL-terminated when
 * buffer != NULL and buffer_size > 0). Returns the full message length, or 0 if ctl is NULL. */
size_t ae_ctl_last_error(const ae_ctl *ctl, char *buffer, size_t buffer_size);

#ifdef __cplusplus
}
#endif

#endif /* AEREBORN_CTL_H */
