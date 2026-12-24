#ifndef DEOS_H
#define DEOS_H

#include <deos/deos_icd.h>
#include <deos/deos_types.h>
#include <deos/deos_frame.h>
#include <deos/deos_codec.h>
#include <deos/deos_registry.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the DEOS protocol stack.
 *
 * @param config The configuration structure for DEOS core.
 * @return 0 on success, negative error code on failure.
 */
int deos_init(const struct deos_config *config);

/**
 * @brief Get active DEOS core configuration.
 *
 * @return Pointer to active configuration.
 */
const struct deos_config *deos_get_config(void);

/**
 * @brief Start the DEOS protocol operations (e.g. start threads).
 *
 * @return 0 on success, negative error code on failure.
 */
int deos_start(void);

/**
 * @brief Send a DEOS message.
 *
 * @param destination Target node ID.
 * @param priority Message priority.
 * @param message_class Message class.
 * @param service Service ID.
 * @param command Command ID.
 * @param payload Pointer to the command-specific payload.
 * @param payload_len Length of the payload (max 60 bytes).
 * @return 0 on success, negative error code on failure.
 */
int deos_send(deos_node_id_t destination, deos_priority_t priority,
              deos_message_class_t message_class, deos_service_id_t service,
              uint8_t command, const void *payload, size_t payload_len);

/**
 * @brief Send a PING message.
 *
 * @param destination Target node ID (Broadcast rejected).
 * @param ping_id 32-bit correlation ID.
 * @return 0 on success, negative error code on failure.
 */
int deos_send_ping(deos_node_id_t destination, uint32_t ping_id);

/**
 * @brief Register a raw application message handler.
 *
 * Use for fire-and-forget streams (SETPOINT), passive listeners (STATUS, EVENT,
 * RESPONSE), or asynchronous REQUEST handlers that reply later via
 * deos_send_telemetry() / deos_send_response().
 *
 * @param message_class Message class to listen for.
 * @param service Service ID to listen for.
 * @param command Command ID to listen for.
 * @param handler Callback function to invoke.
 * @param user_data User data passed to the callback.
 * @return 0 on success, negative error code on failure.
 */
int deos_register_handler(deos_message_class_t message_class,
                          deos_service_id_t service, uint8_t command,
                          deos_message_handler_t handler, void *user_data);

/**
 * @brief Register a compile-time enforced telemetry provider (REQUEST + SUBSCRIBE).
 *
 * The provider returns deos_result_t and writes the raw telemetry body into
 * out_buf (max 59 bytes). DEOS core automatically emits:
 *   - DEOS_CLASS_RESPONSE [result, body] on unicast REQUEST (broadcast ignored),
 *   - DEOS_CLASS_STATUS   [body]         on periodic or automatic ON_CHANGE SUBSCRIBE.
 */
int deos_register_telemetry_handler(deos_service_id_t service, uint8_t command,
                                    deos_telemetry_provider_t provider,
                                    void *user_data);

/**
 * @brief Register a compile-time enforced telemetry provider for a specific local node.
 */
int deos_register_telemetry_handler_for_node(deos_node_id_t local_node,
                                             deos_service_id_t service,
                                             uint8_t command,
                                             deos_telemetry_provider_t provider,
                                             void *user_data);

/**
 * @brief Register a compile-time enforced transactional COMMAND handler.
 *
 * The handler returns deos_result_t and may optionally write up to 59 bytes
 * into out_resp_buf. DEOS core automatically emits DEOS_CLASS_RESPONSE on
 * unicast COMMANDs and suppresses responses on broadcast COMMANDs.
 */
int deos_register_command_handler(deos_service_id_t service, uint8_t command,
                                  deos_command_handler_t handler,
                                  void *user_data);

/**
 * @brief Register a compile-time enforced transactional COMMAND handler for a specific local node.
 */
int deos_register_command_handler_for_node(deos_node_id_t local_node,
                                           deos_service_id_t service,
                                           uint8_t command,
                                           deos_command_handler_t handler,
                                           void *user_data);

/**
 * @brief Register an additional local logical node.
 * Must be called before deos_start().
 */
int deos_register_local_node(deos_node_id_t node_id);

/**
 * @brief Retrieve all registered local logical node IDs (primary + hosted).
 *
 * @param nodes     Output buffer for local node IDs.
 * @param max_nodes Maximum number of entries to write into @p nodes.
 * @return Number of local nodes written into @p nodes.
 */
int deos_get_local_nodes(deos_node_id_t *nodes, int max_nodes);

/**
 * @brief Register a handler for a specific local node.
 */
int deos_register_handler_for_node(deos_node_id_t local_node,
                                   deos_message_class_t message_class,
                                   deos_service_id_t service, uint8_t command,
                                   deos_message_handler_t handler,
                                   void *user_data);

/**
 * @brief Send a DEOS message from a specific local node.
 */
int deos_send_from_node(deos_node_id_t source_node, deos_node_id_t destination,
                        deos_priority_t priority,
                        deos_message_class_t message_class,
                        deos_service_id_t service, uint8_t command,
                        const void *payload, size_t payload_len);

/**
 * @brief Send a HEARTBEAT message.
 *
 * @return 0 on success, negative error code on failure.
 */
int deos_send_heartbeat(deos_state_t current_state);

/**
 * @brief Send a HEARTBEAT message from a specific local node.
 *
 * @param source_node The local node ID sending the heartbeat.
 * @return 0 on success, negative error code on failure.
 */
int deos_send_heartbeat_from_node(deos_node_id_t source_node,
                                  deos_state_t current_state);

/**
 * @brief Send a generic DEOS response.
 *
 * @param original Pointer to the original request/command message.
 * @param result The result code of the operation.
 * @param data Optional response data (up to 59 bytes).
 * @param data_len Length of the optional data.
 * @return 0 on success, negative error code on failure.
 */
int deos_send_response(const deos_message_t *original, deos_result_t result,
                       const void *data, uint8_t data_len);

/**
 * @brief Send telemetry data from a raw REQUEST handler.
 *
 * Automatically chooses the wire message class based on invocation context:
 *   - Inside a SUBSCRIBE / ON_CHANGE tick: emits DEOS_CLASS_STATUS (raw data).
 *   - Inside a direct unicast REQUEST:     emits DEOS_CLASS_RESPONSE ([SUCCESS, data]).
 *
 * @param req_msg  Original (or synthetic subscription) REQUEST message.
 * @param data     Raw telemetry payload bytes (up to 59 bytes).
 * @param data_len Payload length in bytes.
 * @return 0 on success, negative error code on failure.
 */
int deos_send_telemetry(const deos_message_t *req_msg,
                        const void *data, uint8_t data_len);

/**
 * @brief Send a SUBSCRIBE request to a target node.
 *
 * @param destination Target producer node ID.
 * @param service Target service to subscribe to.
 * @param command Target status command to subscribe to.
 * @param interval_ms Desired streaming interval in milliseconds.
 * @param lease_ttl_s Lease duration in seconds (0 = infinite).
 * @return 0 on success, negative error code on failure.
 */
int deos_subscribe(deos_node_id_t destination, deos_service_id_t service,
                   uint8_t command, uint16_t interval_ms, uint16_t lease_ttl_s);

/**
 * @brief Send a SUBSCRIBE request from a specific local node.
 */
int deos_subscribe_from_node(deos_node_id_t source_node, deos_node_id_t destination,
                             deos_service_id_t service, uint8_t command,
                             uint16_t interval_ms, uint16_t lease_ttl_s);

/**
 * @brief Send an UNSUBSCRIBE request to a target node.
 *
 * @param destination Target producer node ID.
 * @param service Target service to unsubscribe from.
 * @param command Target command (0xFF = all commands).
 * @return 0 on success, negative error code on failure.
 */
int deos_unsubscribe(deos_node_id_t destination, deos_service_id_t service, uint8_t command);

/**
 * @brief Send an UNSUBSCRIBE request from a specific local node.
 */
int deos_unsubscribe_from_node(deos_node_id_t source_node, deos_node_id_t destination,
                               deos_service_id_t service, uint8_t command);

/**
 * @brief Notify ON_CHANGE subscribers of a state update for a specific local node.
 *
 * @param local_node The local node ID producing the state change.
 * @param service The service ID of the updated state.
 * @param command The command ID of the updated state.
 * @return Number of subscribers notified, or negative error code.
 */
int deos_subscription_notify_change_for_node(deos_node_id_t local_node,
                                             deos_service_id_t service,
                                             uint8_t command);

/**
 * @brief Notify ON_CHANGE subscribers of a state update (primary local node).
 */
int deos_subscription_notify_change(deos_service_id_t service, uint8_t command);
 
 /**
  * @brief Set node metadata and capabilities for the primary local node.
  *
  * @param hw_type Hardware platform type (e.g. DEOS_HW_TYPE_STM32H5).
  * @param fw_maj Firmware version major.
  * @param fw_min Firmware version minor.
  * @param fw_patch Firmware version patch.
  * @param git_hash 4-byte Git commit hash prefix.
  * @param supported_services Bitmask of supported services (1 << DEOS_SERVICE_...).
  * @return 0 on success, negative error code on failure.
  */
int deos_set_node_info(uint8_t hw_type, uint8_t fw_maj, uint8_t fw_min, uint8_t fw_patch,
                       uint32_t git_hash, uint32_t supported_services);

/**
  * @brief Set node metadata and capabilities for a specific hosted local node.
  */
int deos_set_node_info_for_node(deos_node_id_t node_id, uint8_t hw_type,
                                uint8_t fw_maj, uint8_t fw_min, uint8_t fw_patch,
                                uint32_t git_hash, uint32_t supported_services);

/**
  * @brief Send a NODE_INFO request to query identity/version of a target node.
  *
  * @param destination Target node ID (Broadcast rejected with -EINVAL).
  * @return 0 on success, negative error code on failure.
  */
int deos_send_node_info_request(deos_node_id_t destination);

/**
  * @brief Send a NODE_INFO request from a specific local node.
  */
int deos_send_node_info_request_from_node(deos_node_id_t source_node, deos_node_id_t destination);

/**
  * @brief Transport TX function pointer type.
  */
typedef int (*deos_transport_tx_fn_t)(const deos_message_t *msg);

/**
 * @brief Register a transport interface for the router.
 *
 * @param transport The transport ID.
 * @param tx_fn The transmit function for this transport.
 * @return 0 on success.
 */
int deos_router_register_transport(deos_transport_t transport,
                                   deos_transport_tx_fn_t tx_fn);

/**
 * @brief Get registered transport TX function.
 *
 * @param transport The transport ID.
 * @return TX function pointer or NULL if not registered.
 */
deos_transport_tx_fn_t deos_router_get_transport(deos_transport_t transport);

/**
 * @brief Lookup function pointer type for dynamic routing.
 */
typedef deos_transport_t (*deos_router_lookup_fn_t)(deos_node_id_t destination);

/**
 * @brief Set the application-defined routing table lookup function.
 *
 * @param lookup_fn The lookup function.
 */
void deos_router_set_lookup_fn(deos_router_lookup_fn_t lookup_fn);

/**
 * @brief Optional router ingress filter callback (source binding / ACL policy).
 *
 * Invoked by the router for every message arriving from a non-LOCAL transport
 * before local dispatch or forwarding to other transports.
 *
 * @param msg                Decoded incoming message.
 * @param incoming_transport Physical transport on which the message arrived.
 * @return 0 to allow routing/dispatch, or a negative errno (e.g. -EPERM, -EACCES)
 *         to reject and drop the message.
 */
typedef int (*deos_router_filter_fn_t)(const deos_message_t *msg,
                                       deos_transport_t incoming_transport);

/**
 * @brief Set the application-defined router ingress filter callback.
 *
 * Passing NULL disables ingress filtering (default).
 *
 * @param filter_fn Filter callback function or NULL.
 */
void deos_router_set_ingress_filter(deos_router_filter_fn_t filter_fn);

/**
 * @brief Configure an optional promiscuous traffic-mirror (tap) transport on the router.
 *
 * When set to a registered physical transport (e.g. DEOS_TRANSPORT_USB_CDC),
 * every routed message (local, unicast, CAN broadcast, global broadcast, and
 * overheard same-bus traffic) that did not originate from the mirror transport
 * and was not already transmitted to it by normal routing receives exactly one
 * best-effort non-blocking mirrored copy.
 *
 * Pass DEOS_TRANSPORT_UNKNOWN to disable mirroring (default).
 *
 * @param transport Physical transport ID to mirror traffic to, or DEOS_TRANSPORT_UNKNOWN.
 * @return 0 on success, -EINVAL if invalid.
 */
int deos_router_set_mirror_transport(deos_transport_t transport);

/**
 * @brief Return the incoming transport of the external message currently being
 *        dispatched locally on the calling thread.
 *
 * Returns DEOS_TRANSPORT_LOCAL when called outside an active external router
 * dispatch on the calling thread.
 */
deos_transport_t deos_router_get_current_incoming_transport(void);

/**
 * @brief Return true if the calling thread is currently inside a local handler
 *        invoked for an externally received GLOBAL_BROADCAST (0xFF) message.
 *
 * Local handlers can query this to avoid redundant re-broadcasts that would
 * otherwise violate Split Horizon.
 */
bool deos_router_in_external_broadcast_dispatch(void);

/**
 * @brief Per-transport runtime network statistics snapshot.
 */
struct deos_transport_stats {
    uint32_t rx_frames;          /**< Successfully received frames */
    uint32_t tx_frames;          /**< Successfully transmitted frames */
    uint32_t rx_bytes;           /**< Total received bytes */
    uint32_t tx_bytes;           /**< Total transmitted bytes */
    uint32_t dropped_no_route;   /**< Frames dropped due to unmapped/unavailable route */
    uint32_t dropped_queue_full; /**< Frames dropped due to full TX/RX queue */
    uint32_t crc_errors;         /**< Frame CRC / decode errors */
};

/**
 * @brief Record a successfully received frame and byte count on a transport (lock-free, ISR-safe).
 */
void deos_net_stats_record_rx(deos_transport_t transport, uint32_t bytes);

/**
 * @brief Record a successfully transmitted frame and byte count on a transport (lock-free, ISR-safe).
 */
void deos_net_stats_record_tx(deos_transport_t transport, uint32_t bytes);

/**
 * @brief Record a frame dropped due to missing route or unavailable transport (lock-free, ISR-safe).
 */
void deos_net_stats_record_drop_no_route(deos_transport_t transport);

/**
 * @brief Record a frame dropped due to a full TX/RX queue or ring buffer (lock-free, ISR-safe).
 */
void deos_net_stats_record_drop_queue_full(deos_transport_t transport);

/**
 * @brief Record a wire CRC mismatch or frame decode error on a transport (lock-free, ISR-safe).
 */
void deos_net_stats_record_crc_error(deos_transport_t transport);

/**
 * @brief Read a thread-safe snapshot of runtime statistics for a transport.
 *
 * @param transport Transport ID (0..DEOS_TRANSPORT_COUNT-1).
 * @param out       Destination snapshot struct.
 * @return 0 on success, -EINVAL on invalid arguments.
 */
int deos_net_stats_get(deos_transport_t transport, struct deos_transport_stats *out);

/**
 * @brief Reset all runtime statistics counters for a single transport.
 */
void deos_net_stats_reset(deos_transport_t transport);

/**
 * @brief Reset all runtime statistics counters across all transports.
 */
void deos_net_stats_reset_all(void);

/**
 * @brief Feed an incoming message from a transport into the DEOS core dispatcher.
 *
 * @param msg The received message.
 * @param transport The transport interface it arrived on.
 */
void deos_feed_message(const deos_message_t *msg, deos_transport_t transport);

/**
 * @brief Feed a raw Universal DEOS Transport Frame from a transport into the DEOS core.
 *
 * This function decodes the frame into a deos_message_t, raises a fault if the frame
 * is malformed, and forwards it to the router or local dispatchers.
 *
 * @param frame_data Pointer to the raw universal frame buffer.
 * @param frame_len Length of the raw universal frame.
 * @param transport The transport interface it arrived on.
 * @return 0 on success, negative error code on decode/validation failure.
 */
int deos_feed_frame(const uint8_t *frame_data, size_t frame_len, deos_transport_t transport);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_H */
