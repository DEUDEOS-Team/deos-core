#ifndef DEOS_CAL_H
#define DEOS_CAL_H

#include <stdint.h>
#include <stdbool.h>
#include <deos/deos_icd.h>
#include <deos/deos_types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Return codes for calibration routine start() and step() callbacks.
 */
typedef enum {
    DEOS_CAL_STEP_FAILED  = -1, /* Routine failed; inspect *out_fault_id */
    DEOS_CAL_STEP_RUNNING =  0, /* Routine still in progress */
    DEOS_CAL_STEP_DONE    =  1, /* Routine completed successfully */
    DEOS_CAL_STEP_WAITING =  2  /* Waiting for operator confirmation/action */
} deos_cal_step_result_t;

/*
 * Optional state provider callback used to enforce that the node is in
 * DEOS_STATE_CALIBRATING before accepting CAL_START.
 */
typedef deos_state_t (*deos_cal_state_fn_t)(void *ctx);

/*
 * Hardware-independent calibration routine descriptor registered by each node.
 */
typedef struct {
    uint8_t  routine_id;        /* deos_cal_routine_id_t */
    uint16_t default_timeout_s; /* 0 = fallback to 30 seconds */
    uint16_t valid_bit;         /* Bitmask flag set in status.valid_mask upon save */

    /*
     * Begin the calibration routine.
     * Return DEOS_CAL_STEP_RUNNING for multi-step routines driven by step(),
     * DEOS_CAL_STEP_DONE if completed immediately (e.g. instant zeroing),
     * or DEOS_CAL_STEP_FAILED on precondition/hardware error.
     */
    int (*start)(const struct deos_calibration_start_payload *req,
                 uint16_t *out_fault_id, void *ctx);

    /*
     * Non-blocking periodic step called from deos_cal_tick().
     * May be NULL for instant routines that finish inside start().
     */
    int (*step)(uint8_t *progress_pct, uint8_t *step_id,
                uint16_t *out_fault_id, void *ctx);

    /*
     * Immediately stop actuators/sampling and discard unsaved measurements.
     * Must be safe to call on E-STOP or timeout.
     */
    void (*abort)(void *ctx);

    /*
     * Persist the completed calibration result (e.g. STM32 Flash / Zephyr NVS).
     * Return 0 on success, negative errno on storage failure.
     */
    int (*save)(void *ctx);

    /*
     * Clear persisted calibration data for this routine.
     * Return 0 on success, negative errno on storage failure.
     */
    int (*clear)(void *ctx);
} deos_cal_routine_ops_t;

/**
 * @brief Register a calibration routine for a specific local node.
 *
 * Automatically registers DEOS_SERVICE_CALIBRATION handlers for the node on
 * first routine registration so CAL_START/ABORT/GET_STATUS/SAVE/CLEAR and
 * SUBSCRIBE(CALIBRATION, CAL_GET_STATUS) work out of the box.
 */
int deos_cal_register_routine_for_node(deos_node_id_t local_node,
                                       const deos_cal_routine_ops_t *ops,
                                       void *ctx);

/**
 * @brief Register a calibration routine for the primary local node.
 */
int deos_cal_register_routine(const deos_cal_routine_ops_t *ops, void *ctx);

/**
 * @brief Set a state provider callback for a specific local node.
 *
 * When set, CAL_START is only permitted while the provider returns
 * DEOS_STATE_CALIBRATING.
 */
int deos_cal_set_state_provider_for_node(deos_node_id_t local_node,
                                         deos_cal_state_fn_t state_fn,
                                         void *ctx);

/**
 * @brief Set a state provider callback for the primary local node.
 */
int deos_cal_set_state_provider(deos_cal_state_fn_t state_fn, void *ctx);

/**
 * @brief Initialize/update the valid calibration bitmask (e.g. after loading from NVS at boot).
 */
int deos_cal_set_valid_mask_for_node(deos_node_id_t local_node, uint16_t valid_mask);

/**
 * @brief Initialize/update the valid calibration bitmask for the primary local node.
 */
int deos_cal_set_valid_mask(uint16_t valid_mask);

/**
 * @brief Non-blocking tick to advance any active calibration routines and enforce timeouts.
 *
 * Returns immediately in O(1) without locking when no calibration is active.
 */
void deos_cal_tick(void);

/**
 * @brief Immediately abort any active calibration on a specific local node.
 */
void deos_cal_abort_for_node(deos_node_id_t local_node);

/**
 * @brief Immediately abort all active calibrations across all local nodes (e.g. on E-STOP).
 */
void deos_cal_abort_all(void);

/**
 * @brief Read current calibration status snapshot for a specific local node.
 */
int deos_cal_get_status_for_node(deos_node_id_t local_node,
                                 struct deos_calibration_status_payload *out_status);

/**
 * @brief Read current calibration status snapshot for the primary local node.
 */
int deos_cal_get_status(struct deos_calibration_status_payload *out_status);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_CAL_H */
