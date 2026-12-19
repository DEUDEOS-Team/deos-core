#ifndef DEOS_FAULT_H
#define DEOS_FAULT_H

#include <stdint.h>
#include <stdbool.h>
#include <deos/deos_icd.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Global wire-level fault IDs (deos_fault_id_t), severities
 * (deos_fault_severity_t), states (deos_fault_state_t), and string helpers
 * live exclusively in deos_protocol (<deos/deos_icd.h>, <deos/deos_frame.h>).
 */

#define DEOS_FAULT_MAX_EVENT_TARGETS 4

/*
 * Fault Record Structure (Runtime)
 */
typedef struct
{
    uint16_t fault_id;
    uint8_t severity;
    uint8_t state;
    uint16_t occurrence_count;
    uint32_t last_occurrence_ms;
} deos_fault_record_t;

/**
 * @brief Register a unicast destination node to receive automatic
 *        DEOS_CMD_DIAG_FAULT_EVENT (DEOS_CLASS_EVENT) notifications whenever
 *        an ERROR or CRITICAL fault newly activates or escalates.
 */
int deos_fault_add_event_target(deos_node_id_t target_node);

/**
 * @brief Clear all registered automatic fault event notification targets.
 */
int deos_fault_clear_event_targets(void);

int deos_fault_raise_for_node(deos_node_id_t local_node, uint16_t fault_id, deos_fault_severity_t severity);
int deos_fault_set_inactive_for_node(deos_node_id_t local_node, uint16_t fault_id);
int deos_fault_latch_for_node(deos_node_id_t local_node, uint16_t fault_id);
int deos_fault_clear_for_node(deos_node_id_t local_node, uint16_t fault_id);
int deos_fault_clear_all_for_node(deos_node_id_t local_node);
bool deos_fault_is_active_for_node(deos_node_id_t local_node, uint16_t fault_id);
bool deos_fault_has_active_critical_for_node(deos_node_id_t local_node);

/*
 * Primary local node convenience wrappers
 */
int deos_fault_raise(uint16_t fault_id, deos_fault_severity_t severity);
int deos_fault_set_inactive(uint16_t fault_id);
int deos_fault_latch(uint16_t fault_id);
int deos_fault_clear(uint16_t fault_id);
int deos_fault_clear_all(void);
bool deos_fault_is_active(uint16_t fault_id);
bool deos_fault_has_active_critical(void);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_FAULT_H */
