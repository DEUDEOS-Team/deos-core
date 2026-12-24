#ifndef DEOS_DTC_H
#define DEOS_DTC_H

#include <stdint.h>
#include <stdbool.h>
#include <deos/deos_icd.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Global wire-level DTC IDs (deos_dtc_id_t), severities
 * (deos_dtc_severity_t), states (deos_dtc_state_t), and string helpers
 * live exclusively in deos_protocol (<deos/deos_icd.h>, <deos/deos_frame.h>).
 */

#define DEOS_DTC_MAX_EVENT_TARGETS 4

/*
 * DTC Record Structure (Runtime)
 */
typedef struct
{
    uint16_t dtc_id;
    uint8_t  severity;
    uint8_t  state;
    uint16_t occurrence_count;
    uint32_t last_occurrence_ms;
} deos_dtc_record_t;

/**
 * @brief Register a unicast destination node to receive automatic
 *        DEOS_CMD_DIAG_DTC (DEOS_CLASS_EVENT, 10 B raw record) notifications
 *        whenever a DTC is created, changes state, or escalates in severity.
 */
int deos_dtc_add_event_target(deos_node_id_t target_node);

/**
 * @brief Clear all registered automatic DTC event notification targets.
 */
int deos_dtc_clear_event_targets(void);

int  deos_dtc_raise_for_node(deos_node_id_t local_node, uint16_t dtc_id, deos_dtc_severity_t severity);
int  deos_dtc_set_inactive_for_node(deos_node_id_t local_node, uint16_t dtc_id);
int  deos_dtc_latch_for_node(deos_node_id_t local_node, uint16_t dtc_id);
int  deos_dtc_clear_for_node(deos_node_id_t local_node, uint16_t dtc_id);
int  deos_dtc_clear_all_for_node(deos_node_id_t local_node);
bool deos_dtc_is_active_for_node(deos_node_id_t local_node, uint16_t dtc_id);
bool deos_dtc_has_active_critical_for_node(deos_node_id_t local_node);

/*
 * Primary local node convenience wrappers
 */
int  deos_dtc_raise(uint16_t dtc_id, deos_dtc_severity_t severity);
int  deos_dtc_set_inactive(uint16_t dtc_id);
int  deos_dtc_latch(uint16_t dtc_id);
int  deos_dtc_clear(uint16_t dtc_id);
int  deos_dtc_clear_all(void);
bool deos_dtc_is_active(uint16_t dtc_id);
bool deos_dtc_has_active_critical(void);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_DTC_H */
