#include <deos/deos_state.h>
#include <deos/deos_cal.h>
#include <deos/deos_dtc.h>
#include <deos/deos_ota.h>
#include "deos_internal.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_state, LOG_LEVEL_INF);

struct deos_state_node_ctx {
    atomic_t state;
    atomic_t estop_active;
    deos_node_id_t allowed_sources[DEOS_STATE_MAX_ALLOWED_SOURCES];
    uint8_t allowed_source_count;
    deos_node_id_t safe_sources[DEOS_STATE_MAX_SAFE_SOURCES];
    uint8_t safe_source_count;
    deos_state_validate_fn_t on_validate;
    deos_state_change_fn_t on_change;
    void *cb_ctx;
};

static struct deos_state_node_ctx state_ctxs[DEOS_MAX_LOCAL_NODES];
static struct k_mutex state_lock;      /* Protects allowlist and callback metadata */
static struct k_mutex transition_lock; /* Serializes state decision, commit, and broadcasts */

static bool is_valid_state(deos_state_t s)
{
    return (s <= DEOS_STATE_FAULT);
}

const char *deos_state_name(deos_state_t state)
{
    switch (state) {
        case DEOS_STATE_INIT:        return "INIT";
        case DEOS_STATE_STANDBY:     return "STANDBY";
        case DEOS_STATE_READY:       return "READY";
        case DEOS_STATE_ACTIVE:      return "ACTIVE";
        case DEOS_STATE_CALIBRATING: return "CALIBRATING";
        case DEOS_STATE_SAFE:        return "SAFE";
        case DEOS_STATE_FAULT:       return "FAULT";
        default:                     return "UNKNOWN";
    }
}

bool deos_state_is_transition_allowed(deos_state_t from, deos_state_t to)
{
    if (!is_valid_state(from) || !is_valid_state(to)) {
        return false;
    }
    if (from == to) {
        return true;
    }
    if (to == DEOS_STATE_INIT) {
        return false;
    }
    if (to == DEOS_STATE_SAFE || to == DEOS_STATE_FAULT) {
        return true;
    }

    switch (from) {
        case DEOS_STATE_INIT:
            return (to == DEOS_STATE_STANDBY);

        case DEOS_STATE_STANDBY:
            return (to == DEOS_STATE_READY || to == DEOS_STATE_CALIBRATING);

        case DEOS_STATE_READY:
            return (to == DEOS_STATE_ACTIVE || to == DEOS_STATE_STANDBY);

        case DEOS_STATE_ACTIVE:
            return (to == DEOS_STATE_READY || to == DEOS_STATE_STANDBY);

        case DEOS_STATE_CALIBRATING:
            return (to == DEOS_STATE_STANDBY);

        case DEOS_STATE_SAFE:
            return (to == DEOS_STATE_STANDBY);

        case DEOS_STATE_FAULT:
            return (to == DEOS_STATE_STANDBY);

        default:
            return false;
    }
}

int deos_state_init(void)
{
    k_mutex_init(&state_lock);
    k_mutex_init(&transition_lock);
    memset(state_ctxs, 0, sizeof(state_ctxs));
    for (int i = 0; i < DEOS_MAX_LOCAL_NODES; i++) {
        atomic_set(&state_ctxs[i].state, (atomic_val_t)DEOS_STATE_INIT);
        atomic_set(&state_ctxs[i].estop_active, 0);
    }
    LOG_DBG("State machine manager initialized");
    return 0;
}

deos_state_t deos_state_get_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return DEOS_STATE_UNKNOWN;
    }
    return (deos_state_t)atomic_get(&state_ctxs[idx].state);
}

deos_state_t deos_state_get(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return DEOS_STATE_UNKNOWN;
    }
    return deos_state_get_for_node(cfg->node_id);
}

int deos_get_local_node_state(deos_node_id_t node_id, deos_state_t *state)
{
    if (!state) {
        return -EINVAL;
    }
    int idx = deos_get_local_node_index(node_id);
    if (idx < 0) {
        return -ENOENT;
    }
    *state = (deos_state_t)atomic_get(&state_ctxs[idx].state);
    return 0;
}

int deos_state_allow_source_for_node(deos_node_id_t local_node, deos_node_id_t source_node)
{
    if (source_node == DEOS_NODE_INVALID ||
        source_node == DEOS_NODE_CAN_BROADCAST ||
        source_node == DEOS_NODE_GLOBAL_BROADCAST) {
        return -EINVAL;
    }

    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    k_mutex_lock(&state_lock, K_FOREVER);
    struct deos_state_node_ctx *ctx = &state_ctxs[idx];

    for (uint8_t i = 0; i < ctx->allowed_source_count; i++) {
        if (ctx->allowed_sources[i] == source_node) {
            k_mutex_unlock(&state_lock);
            return 0;
        }
    }

    if (ctx->allowed_source_count >= DEOS_STATE_MAX_ALLOWED_SOURCES) {
        k_mutex_unlock(&state_lock);
        return -ENOSPC;
    }

    ctx->allowed_sources[ctx->allowed_source_count++] = source_node;
    k_mutex_unlock(&state_lock);
    return 0;
}

int deos_state_allow_source(deos_node_id_t source_node)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_allow_source_for_node(cfg->node_id, source_node);
}

int deos_state_clear_allowed_sources_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    k_mutex_lock(&state_lock, K_FOREVER);
    state_ctxs[idx].allowed_source_count = 0;
    k_mutex_unlock(&state_lock);
    return 0;
}

int deos_state_clear_allowed_sources(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_clear_allowed_sources_for_node(cfg->node_id);
}

int deos_state_allow_safe_source_for_node(deos_node_id_t local_node, deos_node_id_t source_node)
{
    if (source_node == DEOS_NODE_INVALID ||
        source_node == DEOS_NODE_CAN_BROADCAST ||
        source_node == DEOS_NODE_GLOBAL_BROADCAST) {
        return -EINVAL;
    }

    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    k_mutex_lock(&state_lock, K_FOREVER);
    struct deos_state_node_ctx *ctx = &state_ctxs[idx];

    for (uint8_t i = 0; i < ctx->safe_source_count; i++) {
        if (ctx->safe_sources[i] == source_node) {
            k_mutex_unlock(&state_lock);
            return 0;
        }
    }

    if (ctx->safe_source_count >= DEOS_STATE_MAX_SAFE_SOURCES) {
        k_mutex_unlock(&state_lock);
        return -ENOSPC;
    }

    ctx->safe_sources[ctx->safe_source_count++] = source_node;
    k_mutex_unlock(&state_lock);
    return 0;
}

int deos_state_allow_safe_source(deos_node_id_t source_node)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_allow_safe_source_for_node(cfg->node_id, source_node);
}

int deos_state_clear_safe_sources_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    k_mutex_lock(&state_lock, K_FOREVER);
    state_ctxs[idx].safe_source_count = 0;
    k_mutex_unlock(&state_lock);
    return 0;
}

int deos_state_clear_safe_sources(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_clear_safe_sources_for_node(cfg->node_id);
}

bool deos_state_is_source_allowed(deos_node_id_t local_node,
                                  deos_node_id_t source_node,
                                  deos_state_t requested_state)
{
    if (source_node == DEOS_NODE_INVALID) {
        return false;
    }

    /* Local self-transition is always allowed */
    if (source_node == local_node) {
        return true;
    }

    /* Fail-safe emergency exception: any valid node may force FAULT */
    if (requested_state == DEOS_STATE_FAULT) {
        return true;
    }

    /*
     * SAFE is strictly operator / physical E-STOP controlled:
     * operator nodes (GROUND_CONTROL, DIAG_TOOL), MAIN_STM32, and
     * any additional physical E-STOP owner explicitly registered via
     * deos_state_allow_safe_source[_for_node]() may command DEOS_STATE_SAFE.
     * Autonomy (ROS_BRIDGE) and non-E-STOP ECUs may only escalate to FAULT.
     */
    if (requested_state == DEOS_STATE_SAFE) {
        if (source_node == DEOS_NODE_MAIN_STM32 ||
            source_node == DEOS_NODE_GROUND_CONTROL ||
            source_node == DEOS_NODE_DIAG_TOOL) {
            return true;
        }

        int safe_idx = deos_get_local_node_index(local_node);
        if (safe_idx < 0) {
            return false;
        }

        bool safe_allowed = false;
        k_mutex_lock(&state_lock, K_FOREVER);
        struct deos_state_node_ctx *sctx = &state_ctxs[safe_idx];
        for (uint8_t i = 0; i < sctx->safe_source_count; i++) {
            if (sctx->safe_sources[i] == source_node) {
                safe_allowed = true;
                break;
            }
        }
        k_mutex_unlock(&state_lock);
        return safe_allowed;
    }

    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return false;
    }

    bool allowed = false;
    k_mutex_lock(&state_lock, K_FOREVER);
    struct deos_state_node_ctx *ctx = &state_ctxs[idx];
    if (ctx->allowed_source_count == 0) {
        /* Open policy until application configures explicit allowlist */
        allowed = true;
    } else {
        for (uint8_t i = 0; i < ctx->allowed_source_count; i++) {
            if (ctx->allowed_sources[i] == source_node) {
                allowed = true;
                break;
            }
        }
    }
    k_mutex_unlock(&state_lock);
    return allowed;
}

int deos_state_set_callbacks_for_node(deos_node_id_t local_node,
                                      deos_state_validate_fn_t on_validate,
                                      deos_state_change_fn_t on_change,
                                      void *ctx)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    k_mutex_lock(&state_lock, K_FOREVER);
    state_ctxs[idx].on_validate = on_validate;
    state_ctxs[idx].on_change   = on_change;
    state_ctxs[idx].cb_ctx      = ctx;
    k_mutex_unlock(&state_lock);
    return 0;
}

int deos_state_set_callbacks(deos_state_validate_fn_t on_validate,
                             deos_state_change_fn_t on_change,
                             void *ctx)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_set_callbacks_for_node(cfg->node_id, on_validate, on_change, ctx);
}

static int apply_state_transition(deos_node_id_t local_node,
                                  deos_state_t new_state,
                                  deos_node_id_t requester,
                                  bool from_global_broadcast,
                                  bool bypass_validate,
                                  bool *out_changed)
{
    if (out_changed) {
        *out_changed = false;
    }
    if (!is_valid_state(new_state)) {
        return -EINVAL;
    }

    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    /*
     * Serialize the full read -> validate -> commit -> side-effect/broadcast
     * path so a stale concurrent transition can never overwrite SAFE/FAULT or
     * emit an out-of-order state broadcast after an emergency transition.
     * Note: Zephyr k_mutex is reentrant for the same thread, and state_lock is
     * always acquired strictly inside transition_lock (never vice-versa).
     */
    k_mutex_lock(&transition_lock, K_FOREVER);

    deos_state_t cur_state = (deos_state_t)atomic_get(&state_ctxs[idx].state);
    if (cur_state == new_state) {
        k_mutex_unlock(&transition_lock);
        return 0;
    }

    if (!deos_state_is_transition_allowed(cur_state, new_state)) {
        LOG_WRN("State transition rejected on %s: %s -> %s (by %s)",
                deos_node_name(local_node), deos_state_name(cur_state),
                deos_state_name(new_state), deos_node_name(requester));
        k_mutex_unlock(&transition_lock);
        return -EACCES;
    }

    /* Block arming or calibrating while a firmware OTA session is active */
    if (deos_ota_is_active() &&
        (new_state == DEOS_STATE_READY ||
         new_state == DEOS_STATE_ACTIVE ||
         new_state == DEOS_STATE_CALIBRATING)) {
        LOG_WRN("State %s -> %s blocked on %s: OTA update session active",
                deos_state_name(cur_state), deos_state_name(new_state),
                deos_node_name(local_node));
        k_mutex_unlock(&transition_lock);
        return -EBUSY;
    }

    /* Block leaving SAFE while local physical E-STOP is still held active */
    if (cur_state == DEOS_STATE_SAFE &&
        new_state == DEOS_STATE_STANDBY &&
        atomic_get(&state_ctxs[idx].estop_active) != 0) {
        LOG_WRN("SAFE -> STANDBY rejected on %s: local physical E-STOP is still active",
                deos_node_name(local_node));
        k_mutex_unlock(&transition_lock);
        return -EACCES;
    }

    /* Block leaving SAFE or FAULT while an active/latched CRITICAL fault exists on this node */
    if ((cur_state == DEOS_STATE_FAULT || cur_state == DEOS_STATE_SAFE) &&
        new_state == DEOS_STATE_STANDBY &&
        deos_dtc_has_active_critical_for_node(local_node)) {
        LOG_WRN("%s -> STANDBY rejected on %s: active CRITICAL fault still present",
                deos_state_name(cur_state), deos_node_name(local_node));
        k_mutex_unlock(&transition_lock);
        return -EACCES;
    }

    deos_state_validate_fn_t validate_fn = NULL;
    deos_state_change_fn_t change_fn = NULL;
    void *cb_ctx = NULL;

    k_mutex_lock(&state_lock, K_FOREVER);
    validate_fn = state_ctxs[idx].on_validate;
    change_fn   = state_ctxs[idx].on_change;
    cb_ctx      = state_ctxs[idx].cb_ctx;
    k_mutex_unlock(&state_lock);

    /* Never invoke user callbacks while holding state_lock */
    if (!bypass_validate && validate_fn != NULL) {
        int vrc = validate_fn(cur_state, new_state, requester, cb_ctx);
        if (vrc != 0) {
            LOG_WRN("State %s -> %s rejected by app guard on %s (rc=%d, req=%s)",
                    deos_state_name(cur_state), deos_state_name(new_state),
                    deos_node_name(local_node), vrc, deos_node_name(requester));
            k_mutex_unlock(&transition_lock);
            return vrc;
        }
    }

    /* Atomic compare-and-swap defense-in-depth against unexpected concurrent state writes */
    if (!atomic_cas(&state_ctxs[idx].state, (atomic_val_t)cur_state, (atomic_val_t)new_state)) {
        LOG_WRN("State %s -> %s aborted on %s: concurrent state change detected",
                deos_state_name(cur_state), deos_state_name(new_state),
                deos_node_name(local_node));
        k_mutex_unlock(&transition_lock);
        return -EAGAIN;
    }
    deos_state_t prev_state = cur_state;

    if (out_changed) {
        *out_changed = true;
    }

    LOG_INF("[%s] State: %s (0x%02X) -> %s (0x%02X) [by %s]",
            deos_node_name(local_node),
            deos_state_name(prev_state), prev_state,
            deos_state_name(new_state), new_state,
            deos_node_name(requester));

    /* Automatically abort active calibrations when leaving CALIBRATING */
    if (prev_state == DEOS_STATE_CALIBRATING && new_state != DEOS_STATE_CALIBRATING) {
        deos_cal_abort_for_node(local_node);
    }

    if (change_fn != NULL) {
        change_fn(prev_state, new_state, requester, from_global_broadcast, cb_ctx);
    }

    k_mutex_unlock(&transition_lock);
    return 0;
}

int deos_state_set_for_node(deos_node_id_t local_node, deos_state_t new_state)
{
    return apply_state_transition(local_node, new_state, local_node, false, false, NULL);
}

int deos_state_set(deos_state_t new_state)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_set_for_node(cfg->node_id, new_state);
}

int deos_state_trigger_estop_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    atomic_set(&state_ctxs[idx].estop_active, 1);
    int frc = deos_dtc_raise_for_node(local_node,
                                      DEOS_DTC_ESTOP_TRIGGERED,
                                      DEOS_DTC_SEVERITY_CRITICAL);
    if (frc != 0) {
        /*
         * Safety guarantee: a full diagnostic fault table (-ENOSPC) must NEVER
         * block a physical E-STOP from entering SAFE and broadcasting emergency SAFE.
         */
        LOG_ERR("[%s] Fault table write failed (%d) during E-STOP; forcing SAFE directly",
                deos_node_name(local_node), frc);
        deos_state_on_critical_fault(local_node, DEOS_DTC_ESTOP_TRIGGERED);
    }
    return 0;
}

int deos_state_trigger_estop(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_trigger_estop_for_node(cfg->node_id);
}

int deos_state_release_estop_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return -EPERM;
    }

    atomic_set(&state_ctxs[idx].estop_active, 0);
    int rc = deos_dtc_set_inactive_for_node(local_node, DEOS_DTC_ESTOP_TRIGGERED);
    return (rc == -ENOENT) ? 0 : rc;
}

int deos_state_release_estop(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_state_release_estop_for_node(cfg->node_id);
}

bool deos_state_is_estop_active_for_node(deos_node_id_t local_node)
{
    int idx = deos_get_local_node_index(local_node);
    if (idx < 0) {
        return false;
    }
    return atomic_get(&state_ctxs[idx].estop_active) != 0;
}

bool deos_state_is_estop_active(void)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return false;
    }
    return deos_state_is_estop_active_for_node(cfg->node_id);
}

void deos_state_on_critical_fault(deos_node_id_t local_node, uint16_t fault_id)
{
    /*
     * E-STOP maps to SAFE; all other CRITICAL hardware/subsystem faults map to FAULT.
     * Spam guard: only emit GLOBAL_BROADCAST when transitioning INTO the emergency state.
     * Hold transition_lock across both the transition and its emergency broadcast so
     * normal broadcasts cannot interleave after an emergency transition.
     */
    deos_state_t target = (fault_id == DEOS_DTC_ESTOP_TRIGGERED)
                              ? DEOS_STATE_SAFE
                              : DEOS_STATE_FAULT;

    k_mutex_lock(&transition_lock, K_FOREVER);

    /* If a hosted node raises a critical fault, also escalate the primary node */
    const struct deos_config *cfg = deos_get_config();
    deos_node_id_t state_node = local_node;
    if (cfg && local_node != cfg->node_id) {
        apply_state_transition(local_node, target, local_node, true, true, NULL);
        state_node = cfg->node_id;
    }

    bool changed = false;
    /*
     * Mark from_global_broadcast=true so the app's on_change callback does NOT
     * emit a second duplicate broadcast; we send the single PRIO_EMERGENCY broadcast below.
     */
    int rc = apply_state_transition(state_node, target, local_node, true, true, &changed);
    if (rc == 0 && changed) {
        uint8_t st_byte = (uint8_t)target;
        int send_rc = deos_send_from_node(local_node, DEOS_NODE_GLOBAL_BROADCAST,
                                          DEOS_PRIO_EMERGENCY, DEOS_CLASS_COMMAND,
                                          DEOS_SERVICE_SYSTEM, DEOS_CMD_SYSTEM_STATE,
                                          &st_byte, sizeof(st_byte));
        if (send_rc != 0) {
            LOG_ERR("Failed to broadcast emergency %s from %s: %d",
                    deos_state_name(target), deos_node_name(local_node), send_rc);
        }
    }

    k_mutex_unlock(&transition_lock);
}

void deos_state_handle_get_state(const deos_message_t *msg)
{
    if (!msg) {
        return;
    }
    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
        msg->destination == DEOS_NODE_CAN_BROADCAST) {
        return;
    }

    deos_state_t cur = deos_state_get_for_node(msg->destination);
    if (cur == DEOS_STATE_UNKNOWN) {
        return;
    }

    uint8_t st_byte = (uint8_t)cur;
    deos_send_response(msg, DEOS_RESULT_SUCCESS, &st_byte, sizeof(st_byte));
}

int deos_state_handle_set_state(const deos_message_t *msg)
{
    if (!msg) {
        return -EINVAL;
    }

    bool is_broadcast = (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
                         msg->destination == DEOS_NODE_CAN_BROADCAST);
    bool is_global_bcast = (msg->destination == DEOS_NODE_GLOBAL_BROADCAST);

    if (msg->payload_len != 1) {
        LOG_WRN("SET_STATE invalid payload len: %u (from %s)",
                msg->payload_len, deos_node_name(msg->source));
        if (!is_broadcast) {
            deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
        }
        return -EINVAL;
    }

    deos_state_t req_state = (deos_state_t)msg->payload[0];
    if (!is_valid_state(req_state)) {
        if (!is_broadcast) {
            deos_send_response(msg, DEOS_RESULT_OUT_OF_RANGE, NULL, 0);
        }
        return -EINVAL;
    }

    deos_node_id_t targets[DEOS_MAX_LOCAL_NODES];
    int target_count = 0;

    if (is_broadcast) {
        target_count = deos_get_local_nodes(targets, DEOS_MAX_LOCAL_NODES);
    } else if (deos_is_local_node(msg->destination)) {
        targets[0] = msg->destination;
        target_count = 1;
    } else {
        return -ENOENT;
    }

    const struct deos_config *cfg = deos_get_config();
    const deos_node_id_t primary_node = cfg ? cfg->node_id : DEOS_NODE_INVALID;
    int primary_rc = 0;

    for (int i = 0; i < target_count; i++) {
        deos_node_id_t local_node = targets[i];

        /* Ignore our own broadcast loopback */
        if (is_broadcast && msg->source == local_node) {
            continue;
        }

        if (!deos_state_is_source_allowed(local_node, msg->source, req_state)) {
            LOG_WRN("SET_STATE(%s) from unauthorized source %s rejected on %s",
                    deos_state_name(req_state), deos_node_name(msg->source),
                    deos_node_name(local_node));
            if (!is_broadcast) {
                deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0);
            }
            if (local_node == primary_node) {
                primary_rc = -EACCES;
                if (is_broadcast) {
                    /* Primary router node rejected broadcast: do not transition hosted nodes */
                    break;
                }
            }
            continue;
        }

        /* Emergency SAFE/FAULT bypasses normal app guard on broadcast */
        bool bypass = (req_state == DEOS_STATE_SAFE || req_state == DEOS_STATE_FAULT);
        int rc = apply_state_transition(local_node, req_state, msg->source,
                                        is_global_bcast, bypass, NULL);

        if (local_node == primary_node && rc != 0) {
            primary_rc = rc;
            if (is_broadcast) {
                /* Primary router node rejected broadcast: stop applying to hosted nodes */
                break;
            }
        }

        if (!is_broadcast) {
            if (rc == 0) {
                uint8_t cur_byte = (uint8_t)deos_state_get_for_node(local_node);
                deos_send_response(msg, DEOS_RESULT_SUCCESS, &cur_byte, sizeof(cur_byte));
            } else if (rc == -EINVAL) {
                deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
            } else {
                deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0);
            }
        }
    }

    return primary_rc;
}
