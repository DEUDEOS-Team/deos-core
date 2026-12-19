#ifndef DEOS_STATE_H
#define DEOS_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <deos/deos_icd.h>
#include <deos/deos_types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEOS_STATE_MAX_ALLOWED_SOURCES   8
#define DEOS_STATE_MAX_SAFE_SOURCES      4
#define DEOS_STATE_MAX_EMERGENCY_TARGETS 12

/**
 * @brief Application-specific transition guard callback.
 *
 * Return 0 to permit the transition, or a negative errno (e.g. -EACCES, -EBUSY)
 * to reject it with DEOS_RESULT_NOT_ALLOWED.
 */
typedef int (*deos_state_validate_fn_t)(deos_state_t current_state,
                                        deos_state_t requested_state,
                                        deos_node_id_t requester,
                                        void *ctx);

/**
 * @brief Application-specific side-effect callback invoked after state changes.
 *
 * @param old_state Previous state.
 * @param new_state Newly active state.
 * @param requester Originating node ID (local node if programmatic).
 * @param ctx       User context pointer.
 */
typedef void (*deos_state_change_fn_t)(deos_state_t old_state,
                                       deos_state_t new_state,
                                       deos_node_id_t requester,
                                       void *ctx);

/**
 * @brief Get current state of the primary local node.
 */
deos_state_t deos_state_get(void);

/**
 * @brief Get current state of a specific local node.
 */
deos_state_t deos_state_get_for_node(deos_node_id_t local_node);

/**
 * @brief Check whether transition (from -> to) is permitted by the 7x7 DEOS state matrix.
 */
bool deos_state_is_transition_allowed(deos_state_t from, deos_state_t to);

/**
 * @brief Programmatically transition the primary local node to new_state.
 *
 * Enforces the 7x7 transition matrix, active-critical-fault guard on FAULT->STANDBY,
 * and the application on_validate callback.
 *
 * @return 0 on success (including idempotent no-op), negative errno on rejection.
 */
int deos_state_set(deos_state_t new_state);

/**
 * @brief Programmatically transition a specific local node to new_state.
 */
int deos_state_set_for_node(deos_node_id_t local_node, deos_state_t new_state);

/**
 * @brief Trigger a physical E-STOP event on the primary local node.
 *
 * Latches the local E-STOP hold flag, transitions to DEOS_STATE_SAFE, and notifies
 * DEOS_NODE_MAIN_STM32 (or triggers MainApp's unicast fan-out on the main node).
 * Leaving SAFE is blocked until deos_state_release_estop() is called and an
 * operator commands STANDBY.
 */
int deos_state_trigger_estop(void);

/**
 * @brief Trigger a physical E-STOP event on a specific local node.
 */
int deos_state_trigger_estop_for_node(deos_node_id_t local_node);

/**
 * @brief Release the active physical E-STOP hold on the primary local node.
 *
 * Clears the active hold interlock while keeping the node in latched
 * DEOS_STATE_SAFE until an operator explicitly commands SET_STATE(STANDBY).
 */
int deos_state_release_estop(void);

/**
 * @brief Release the active physical E-STOP hold on a specific local node.
 */
int deos_state_release_estop_for_node(deos_node_id_t local_node);

/**
 * @brief Query whether a local physical E-STOP is currently held active (primary node).
 */
bool deos_state_is_estop_active(void);

/**
 * @brief Query whether a local physical E-STOP is currently held active on a specific local node.
 */
bool deos_state_is_estop_active_for_node(deos_node_id_t local_node);

/**
 * @brief Add a node ID to the authorized SET_STATE source allowlist (primary node).
 *
 * If no sources are added, all valid nodes are accepted. Once at least one source
 * is added, only listed sources may issue normal SET_STATE commands.
 * Entering DEOS_STATE_FAULT is always permitted from any valid node.
 * Entering DEOS_STATE_SAFE is restricted to operator nodes (GROUND_CONTROL,
 * DIAG_TOOL), MAIN_STM32, the local node itself, and any additional
 * physical E-STOP owner nodes explicitly authorized via deos_state_allow_safe_source().
 */
int deos_state_allow_source(deos_node_id_t source_node);

/**
 * @brief Add a node ID to the authorized SET_STATE source allowlist for a specific local node.
 */
int deos_state_allow_source_for_node(deos_node_id_t local_node, deos_node_id_t source_node);

/**
 * @brief Clear all entries in the SET_STATE source allowlist (primary node).
 */
int deos_state_clear_allowed_sources(void);

/**
 * @brief Clear all entries in the SET_STATE source allowlist for a specific local node.
 */
int deos_state_clear_allowed_sources_for_node(deos_node_id_t local_node);

/**
 * @brief Authorize an additional node (e.g. a remote ECU hosting a physical E-STOP
 *        button) to command DEOS_STATE_SAFE on the primary local node.
 */
int deos_state_allow_safe_source(deos_node_id_t source_node);

/**
 * @brief Authorize an additional node to command DEOS_STATE_SAFE on a specific local node.
 */
int deos_state_allow_safe_source_for_node(deos_node_id_t local_node, deos_node_id_t source_node);

/**
 * @brief Clear all additional DEOS_STATE_SAFE source entries (primary node).
 */
int deos_state_clear_safe_sources(void);

/**
 * @brief Clear all additional DEOS_STATE_SAFE source entries for a specific local node.
 */
int deos_state_clear_safe_sources_for_node(deos_node_id_t local_node);

/**
 * @brief Register a vehicle peer node to receive direct DEOS_PRIO_EMERGENCY
 *        unicast SET_STATE(FAULT/SAFE) escalation when this endpoint raises a
 *        CRITICAL fault. If no targets are registered, falls back to MAIN_STM32.
 */
int deos_state_add_emergency_target(deos_node_id_t target_node);

/**
 * @brief Clear all registered direct emergency escalation targets.
 */
int deos_state_clear_emergency_targets(void);

/**
 * @brief Check whether source_node is authorized to request requested_state on local_node.
 */
bool deos_state_is_source_allowed(deos_node_id_t local_node,
                                  deos_node_id_t source_node,
                                  deos_state_t requested_state);

/**
 * @brief Register application validation and side-effect callbacks (primary node).
 */
int deos_state_set_callbacks(deos_state_validate_fn_t on_validate,
                             deos_state_change_fn_t on_change,
                             void *ctx);

/**
 * @brief Register application validation and side-effect callbacks for a specific local node.
 */
int deos_state_set_callbacks_for_node(deos_node_id_t local_node,
                                      deos_state_validate_fn_t on_validate,
                                      deos_state_change_fn_t on_change,
                                      void *ctx);

/**
 * @brief Human-readable string name of a deos_state_t value.
 */
const char *deos_state_name(deos_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_STATE_H */
