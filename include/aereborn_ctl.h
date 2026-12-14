#ifndef AEREBORN_CTL_H
#define AEREBORN_CTL_H

#include "aereborn.h"

/* AEReborn C11 remote control SDK. Link against aereborn::ctl.
 * Connects exclusively over local loopback (127.0.0.1) to a running AudioCenter
 * and automatically reconnects in the background if the connection drops.
 * Control calls are thread-safe per client instance and serialize on one connection.
 * Strings are NUL-terminated and borrowed for the duration of the call. */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ae_ctl ae_ctl;

/* Return a static message with program lifetime (standalone symbol in aereborn::ctl). */
const char *ae_ctl_strerror(ae_status status);

/* Create and destroy a disconnected loopback control client. Passing NULL to destroy is safe. */
ae_status ae_ctl_create(ae_ctl **out);
void ae_ctl_destroy(ae_ctl *ctl);

/* Connect to 127.0.0.1:port and enable background auto-reconnect.
 * Returns AE_IOFAILED/AE_TIMEOUT if the server is not yet up while keeping auto-reconnect active. */
ae_status ae_ctl_connect(ae_ctl *ctl, uint16_t port);
void ae_ctl_disconnect(ae_ctl *ctl);
bool ae_ctl_connected(const ae_ctl *ctl);

/* Each call resolves the exact nonempty UTF-8 name on the server. Ports are zero-based.
 * Calls during reconnection return AE_IOFAILED. Commands are never replayed. */
ae_status ae_ctl_set_gain(ae_ctl *ctl, const char *matrix, float gain);
ae_status ae_ctl_set_imute(ae_ctl *ctl, const char *name, size_t port, bool muted);
ae_status ae_ctl_set_omute(ae_ctl *ctl, const char *name, size_t port, bool muted);

/* NULL or empty addresses are wildcards. The sender token is always exact. */
ae_status ae_ctl_set_net_muted(ae_ctl *ctl, const char *receiver, const char *session_ip,
                               const char *gateway_ip, uint8_t send_token, bool muted);

ae_status ae_ctl_add_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                     uint16_t port, uint8_t recv_token);
ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                        uint16_t port, uint8_t recv_token);
ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, const char *sender);

/* Play a server-local WAV file on a named Player node. Repeat counts extra passes
 * (0 plays once, negative loops). Gain must be finite and nonnegative (1.0f is unity). */
ae_status ae_ctl_play(ae_ctl *ctl, const char *player, const char *path,
                      int repeat, bool high, float gain);
/* Stop a playing path on a named Player node. Pass NULL or "" to stop all voices. */
ae_status ae_ctl_stop_play(ae_ctl *ctl, const char *player, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* AEREBORN_CTL_H */
