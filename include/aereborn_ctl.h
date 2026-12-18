/**
 * @file aereborn_ctl.h
 * @brief C11 client for controlling an AEReborn service over TCP.
 * Link with aereborn. Each command resolves an exact, case-sensitive UTF-8 node name on the
 * service. Assign names with ae_set_name().
 * @note Use ae_ctl_open() for a connected client. To retry even when the first connection fails,
 * use ae_ctl_create() followed by ae_ctl_connect(). Release either client with ae_ctl_destroy().
 * @note Commands serialize on one connection per client and can block. Calls before connecting or
 * after disconnecting return AE_ESTATE. During reconnection they return AE_IOFAILED. Commands are
 * never replayed.
 * @note Strings are NUL-terminated and borrowed for the duration of the call.
 */
#ifndef AEREBORN_CTL_H
#define AEREBORN_CTL_H

#include "aereborn.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @name Control client lifecycle
 *  @{ */

/// @brief Opaque client owning a TCP connection and its reconnect worker.
typedef struct ae_ctl ae_ctl;

/**
 * @brief Create a control client and connect to the audio service.
 * @note After a successful connection the client reconnects automatically if the connection drops.
 * On failure, *out is unchanged and no client or reconnect worker remains.
 * @param ip Unicast IPv4 address. NULL or empty selects 127.0.0.1.
 * @param port Nonzero TCP port returned by ae_diag_port() on the service.
 * @param[out] out New connected client on success. Release with ae_ctl_destroy().
 * @return AE_OK if connected, AE_EPARAM for an invalid address, port or output pointer, AE_IOFAILED or
 * AE_TIMEOUT if the initial connection fails, or another error.
 */
AE_API ae_status ae_ctl_open(const char *ip, uint16_t port, ae_ctl **out);

/**
 * @brief Create a disconnected control client.
 * @param[out] out New client on success. Release with ae_ctl_destroy().
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_create(ae_ctl **out);

/**
 * @brief Stop reconnection, close the socket and release the client.
 * @note All external calls on this client must have returned.
 * @param ctl Client to destroy, or NULL.
 */
AE_API void ae_ctl_destroy(ae_ctl *ctl);

/**
 * @brief Connect to the audio service and enable background reconnection.
 * @note The client keeps retrying after connection failure until disconnected or destroyed.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param ip Unicast IPv4 address. NULL or empty selects 127.0.0.1.
 * @param port Nonzero TCP port returned by ae_diag_port() on the service.
 * @return AE_OK if connected, AE_EPARAM for an invalid client, address or port, AE_IOFAILED or AE_TIMEOUT
 * if the initial connection fails, or another error.
 */
AE_API ae_status ae_ctl_connect(ae_ctl *ctl, const char *ip, uint16_t port);

/**
 * @brief Stop automatic reconnection and close the current connection.
 * @param ctl Client to disconnect, or NULL.
 */
AE_API void ae_ctl_disconnect(ae_ctl *ctl);

/**
 * @brief Check the current connection state.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @return True for an open connection. A NULL or disconnected client returns false.
 */
AE_API bool ae_ctl_connected(const ae_ctl *ctl);

/** @} */

/** @name Named node controls
 *  @{ */

/**
 * @brief Set the gain target of a named matrix.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param matrix Exact UTF-8 name of the matrix.
 * @param gain Finite linear gain, with 1.0f for unity.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_set_gain(ae_ctl *ctl, const char *matrix, float gain);

/**
 * @brief Update the mute state of a named node input.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param name Exact nonempty UTF-8 node name.
 * @param port Zero-based input port index.
 * @param muted True to mute, false to unmute.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_set_imute(ae_ctl *ctl, const char *name, size_t port, bool muted);

/**
 * @brief Update the mute state of a named node output.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param name Exact nonempty UTF-8 node name.
 * @param port Zero-based output port index.
 * @param muted True to mute, false to unmute.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_set_omute(ae_ctl *ctl, const char *name, size_t port, bool muted);

/**
 * @brief Add or remove a receiver mute rule.
 * @note Any matching rule keeps a source muted. Removing a rule leaves other rules intact.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param receiver Exact UTF-8 name of the network receiver.
 * @param session_ip Source IPv4 in the packet header, or NULL or empty to match any.
 * @param gateway_ip UDP peer IPv4, or NULL or empty to match any.
 * @param send_token Exact sender token, including zero.
 * @param muted True to add the rule, false to remove it.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_set_net_muted(ae_ctl *ctl, const char *receiver, const char *session_ip,
                                          const char *gateway_ip, uint8_t send_token, bool muted);

/**
 * @brief Add a UDP destination identified by IP, port and receive token.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param sender Exact UTF-8 name of the network sender.
 * @param ip Destination unicast IPv4 address in dotted decimal.
 * @param port Nonzero destination UDP port.
 * @param recv_token Receive token at the destination.
 * @return AE_OK on success, AE_DUPLICATE for an existing destination, or a control error.
 */
AE_API ae_status ae_ctl_add_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                                uint16_t port, uint8_t recv_token);

/**
 * @brief Remove one exact UDP destination.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param sender Exact UTF-8 name of the network sender.
 * @param ip Destination unicast IPv4 address in dotted decimal.
 * @param port Nonzero destination UDP port.
 * @param recv_token Receive token at the destination.
 * @return AE_OK on success, AE_ECONN if absent, or a control error.
 */
AE_API ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                                   uint16_t port, uint8_t recv_token);

/**
 * @brief End outgoing streams and clear all destinations.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param sender Exact UTF-8 name of the network sender.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, const char *sender);

/**
 * @brief Schedule a WAV voice on a running player.
 * @note Mono audio is copied to every output channel. Later read errors are recorded in the diagnostic journal.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param player Exact UTF-8 name of the player.
 * @param path Readable WAV path on the audio service host.
 * @param repeat Extra passes, zero for one play or negative for an infinite loop.
 * @param high True to route to output 1, false for output 0.
 * @param gain Finite nonnegative linear gain. Use 1.0f for unity.
 * @return AE_OK when accepted, AE_ESTATE outside the running plan, AE_BUSY for an active path or
 * full player, or a file, format or control error.
 */
AE_API ae_status ae_ctl_play(ae_ctl *ctl, const char *player, const char *path,
                                 int repeat, bool high, float gain);

/**
 * @brief Stop one path or all voices on a player.
 * @param ctl Control client returned by ae_ctl_create() or ae_ctl_open().
 * @param player Exact UTF-8 name of the player.
 * @param path Original playback path, or NULL or empty to stop all voices.
 * @return AE_OK even for an idle path, or a control error.
 */
AE_API ae_status ae_ctl_stop_play(ae_ctl *ctl, const char *player, const char *path);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* AEREBORN_CTL_H */
