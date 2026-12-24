#ifndef DEOS_INTERNAL_H
#define DEOS_INTERNAL_H

#include <deos/deos_types.h>
#include <deos/deos.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_DEOS_MAX_LOCAL_NODES
#define DEOS_MAX_LOCAL_NODES CONFIG_DEOS_MAX_LOCAL_NODES
#else
#define DEOS_MAX_LOCAL_NODES 4
#endif

#ifdef CONFIG_DEOS_MAX_DTC_RECORDS
#define DEOS_MAX_DTC_RECORDS CONFIG_DEOS_MAX_DTC_RECORDS
#else
#define DEOS_MAX_DTC_RECORDS 32
#endif

#ifdef CONFIG_DEOS_MAX_SUBSCRIPTIONS
#define DEOS_MAX_SUBSCRIPTIONS CONFIG_DEOS_MAX_SUBSCRIPTIONS
#else
#define DEOS_MAX_SUBSCRIPTIONS 8
#endif

#ifdef CONFIG_DEOS_MAX_CAL_ROUTINES
#define DEOS_MAX_CAL_ROUTINES CONFIG_DEOS_MAX_CAL_ROUTINES
#else
#define DEOS_MAX_CAL_ROUTINES 8
#endif

/*
 * Endian Helpers (Provided by deos_protocol)
 */
#include <deos/deos_codec.h>

/*
 * Sequence and Node Management
 */
uint8_t deos_next_sequence_for_node(deos_node_id_t node_id);
bool deos_is_local_node(deos_node_id_t node_id);
int deos_get_local_node_index(deos_node_id_t node_id);
int deos_get_local_nodes(deos_node_id_t *nodes, int max_nodes);
int deos_get_local_node_state(deos_node_id_t node_id, deos_state_t *state);

/*
 * Dispatcher (deos_dispatch.c)
 */
int deos_dispatch_init(void);
void deos_dispatch(const deos_message_t *msg, deos_transport_t incoming_transport);
int deos_dispatch_local(const deos_message_t *msg);
const deos_registry_entry_t *deos_dispatch_find_entry(
    deos_node_id_t local_node,
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command);
deos_message_handler_t deos_dispatch_find_handler(
    deos_node_id_t local_node,
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command,
    void **out_user_data);

/*
 * Subscription Engine (deos_subscription.c)
 */
int deos_subscription_init(void);
int deos_subscription_start(void);
void deos_subscription_handle_subscribe(const deos_message_t *msg);
void deos_subscription_handle_unsubscribe(const deos_message_t *msg);
void deos_subscription_process(void);
bool deos_subscription_is_active_on_current_thread(void);

/*
 * Network / System (deos_network.c)
 */
void deos_handle_ping(const deos_message_t *msg);
void deos_handle_node_info(const deos_message_t *msg);
int  deos_network_get_node_info(deos_node_id_t node_id, struct deos_node_info_payload *out);
int deos_net_stats_init(void);
void deos_net_stats_handle_get(const deos_message_t *msg);

/*
 * Router (deos_router.c)
 */
int deos_router_init(void);
void deos_route_message(const deos_message_t *msg, deos_transport_t incoming_transport);
deos_transport_tx_fn_t deos_router_get_transport(deos_transport_t transport);

/*
 * DTC Management (deos_dtc.c)
 */
int  deos_dtc_init(void);
void deos_dtc_on_started(void);
void deos_dtc_handle_get_dtcs(const deos_message_t *msg);
void deos_dtc_handle_clear_dtcs(const deos_message_t *msg);

/*
 * Calibration Engine (deos_cal.c)
 */
int deos_cal_init(void);

/*
 * State Machine Manager (deos_state.c)
 */
int deos_state_init(void);
void deos_state_handle_get_state(const deos_message_t *msg);
int deos_state_handle_set_state(const deos_message_t *msg);
void deos_state_on_critical_fault(deos_node_id_t local_node, uint16_t fault_id);

/*
 * OTA Bootloader Engine (deos_ota.c)
 */
int deos_ota_init(void);
int deos_ota_handle_message(const deos_message_t *msg);

/*
 * Core Internal Access
 */
const struct deos_config *deos_get_config(void);
bool deos_is_started(void);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_INTERNAL_H */
