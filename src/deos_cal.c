#include <deos/deos_cal.h>
#include <deos/deos_fault.h>
#include <deos/deos_state.h>
#include "deos_internal.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_cal, LOG_LEVEL_INF);

#define DEOS_CAL_DEFAULT_TIMEOUT_S 30U

struct deos_cal_routine_slot {
    bool in_use;
    deos_cal_routine_ops_t ops;
    void *ctx;
};

struct deos_cal_node_ctx {
    bool handlers_registered;
    deos_cal_state_fn_t state_fn;
    void *state_ctx;

    struct deos_cal_routine_slot routines[DEOS_MAX_CAL_ROUTINES];

    /* Runtime state */
    deos_cal_state_t cal_state;
    uint8_t  active_routine;
    uint8_t  active_flags;
    uint8_t  progress_pct;
    uint8_t  step_id;
    uint16_t last_fault_id;
    uint16_t valid_mask;
    int      active_slot_idx;
    int64_t  deadline_ms;
};

static struct deos_cal_node_ctx node_ctxs[DEOS_MAX_LOCAL_NODES];
static struct k_mutex cal_lock;
static atomic_t active_cal_count = ATOMIC_INIT(0);

static void encode_status_locked(const struct deos_cal_node_ctx *nc,
                                 struct deos_calibration_status_payload *out)
{
    memset(out, 0, sizeof(*out));
    out->cal_state      = (uint8_t)nc->cal_state;
    out->active_routine = nc->active_routine;
    out->progress_pct   = nc->progress_pct;
    out->step_id        = nc->step_id;
    deos_put_u16_le((uint8_t *)&out->last_fault_id, nc->last_fault_id);
    deos_put_u16_le((uint8_t *)&out->valid_mask, nc->valid_mask);
}

static int find_routine_slot_locked(const struct deos_cal_node_ctx *nc, uint8_t routine_id)
{
    for (int i = 0; i < DEOS_MAX_CAL_ROUTINES; i++) {
        if (nc->routines[i].in_use && nc->routines[i].ops.routine_id == routine_id) {
            return i;
        }
    }
    return -1;
}

static bool is_state_active(deos_cal_state_t s)
{
    return (s == DEOS_CAL_STATE_IN_PROGRESS || s == DEOS_CAL_STATE_WAITING_OPERATOR);
}

static deos_result_t handle_cal_start(const deos_message_t *msg,
                                      uint8_t *out_resp_buf,
                                      uint8_t *out_resp_len,
                                      void *user_data)
{
    ARG_UNUSED(out_resp_buf);
    ARG_UNUSED(out_resp_len);
    ARG_UNUSED(user_data);

    deos_node_id_t local_node = msg->destination;
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    if (msg->payload_len != sizeof(struct deos_calibration_start_payload)) {
        LOG_WRN("CAL_START invalid payload len: %u", msg->payload_len);
        return DEOS_RESULT_INVALID_PARAMETER;
    }

    struct deos_calibration_start_payload req;
    memcpy(&req, msg->payload, sizeof(req));
    uint16_t req_timeout_s = deos_get_u16_le((const uint8_t *)&req.timeout_s);
    int32_t  req_arg0      = deos_get_i32_le((const uint8_t *)&req.arg0);
    req.timeout_s = req_timeout_s;
    req.arg0      = req_arg0;

    deos_cal_state_fn_t state_fn = NULL;
    void *state_ctx = NULL;
    deos_cal_routine_ops_t ops;
    void *routine_ctx = NULL;
    int slot_idx = -1;

    k_mutex_lock(&cal_lock, K_FOREVER);
    struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];

    if (is_state_active(nc->cal_state)) {
        k_mutex_unlock(&cal_lock);
        LOG_WRN("CAL_START rejected on %s: already busy (routine %s)",
                deos_node_name(local_node), deos_cal_routine_name(nc->active_routine));
        return DEOS_RESULT_BUSY;
    }

    slot_idx = find_routine_slot_locked(nc, req.routine_id);
    if (slot_idx < 0) {
        k_mutex_unlock(&cal_lock);
        LOG_WRN("CAL_START unsupported routine 0x%02X on %s",
                req.routine_id, deos_node_name(local_node));
        return DEOS_RESULT_UNSUPPORTED;
    }

    state_fn    = nc->state_fn;
    state_ctx   = nc->state_ctx;
    ops         = nc->routines[slot_idx].ops;
    routine_ctx = nc->routines[slot_idx].ctx;
    k_mutex_unlock(&cal_lock);

    /* Enforce global DEOS_STATE_CALIBRATING precondition (skip for MAIN ALL_AUTO orchestrator) */
    if (req.routine_id != DEOS_CAL_ROUTINE_ALL_AUTO) {
        deos_state_t cur_state = (state_fn != NULL) ? state_fn(state_ctx) : deos_state_get_for_node(local_node);
        if (cur_state != DEOS_STATE_CALIBRATING) {
            LOG_WRN("CAL_START rejected on %s: node not in CALIBRATING state (cur=%s)",
                    deos_node_name(local_node), deos_state_name(cur_state));
            deos_fault_raise_for_node(local_node, DEOS_FAULT_CAL_PRECONDITION_FAILED,
                                      DEOS_FAULT_SEVERITY_WARNING);
            return DEOS_RESULT_NOT_ALLOWED;
        }
    }

    uint16_t fault_id = 0;
    int start_res = ops.start(&req, &fault_id, routine_ctx);

    if (start_res == DEOS_CAL_STEP_FAILED || start_res < 0) {
        if (fault_id == 0) {
            fault_id = DEOS_FAULT_CAL_PRECONDITION_FAILED;
        }
        k_mutex_lock(&cal_lock, K_FOREVER);
        nc->cal_state      = DEOS_CAL_STATE_FAILED;
        nc->active_routine = req.routine_id;
        nc->active_flags   = req.flags;
        nc->progress_pct   = 0;
        nc->step_id        = 0;
        nc->last_fault_id  = fault_id;
        nc->active_slot_idx = -1;
        k_mutex_unlock(&cal_lock);

        deos_fault_raise_for_node(local_node, fault_id, DEOS_FAULT_SEVERITY_WARNING);
        deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                 DEOS_CMD_CAL_STATUS);
        return DEOS_RESULT_NOT_ALLOWED;
    }

    if (start_res == DEOS_CAL_STEP_DONE) {
        bool do_auto_save = ((req.flags & DEOS_CAL_FLAG_AUTO_SAVE) != 0) &&
                            ((req.flags & DEOS_CAL_FLAG_DRY_RUN) == 0);
        deos_cal_state_t final_state = DEOS_CAL_STATE_COMPLETED_UNSAVED;
        uint16_t save_fault = 0;

        if (do_auto_save && ops.save != NULL) {
            if (ops.save(routine_ctx) == 0) {
                final_state = DEOS_CAL_STATE_SAVED;
            } else {
                final_state = DEOS_CAL_STATE_FAILED;
                save_fault = DEOS_FAULT_CAL_STORAGE_ERROR;
            }
        }

        k_mutex_lock(&cal_lock, K_FOREVER);
        nc->cal_state       = final_state;
        nc->active_routine  = req.routine_id;
        nc->active_flags    = req.flags;
        nc->progress_pct    = (final_state == DEOS_CAL_STATE_FAILED) ? 0 : 100;
        nc->step_id         = 0;
        nc->last_fault_id   = save_fault;
        nc->active_slot_idx = slot_idx;
        if (final_state == DEOS_CAL_STATE_SAVED) {
            nc->valid_mask |= ops.valid_bit;
        }
        k_mutex_unlock(&cal_lock);

        if (save_fault != 0) {
            deos_fault_raise_for_node(local_node, save_fault, DEOS_FAULT_SEVERITY_ERROR);
        }
        deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                 DEOS_CMD_CAL_STATUS);
        return (save_fault == 0) ? DEOS_RESULT_SUCCESS : DEOS_RESULT_INTERNAL_ERROR;
    }

    /* Multi-step routine now in progress */
    uint16_t eff_timeout_s = (req.timeout_s != 0) ? req.timeout_s :
                             ((ops.default_timeout_s != 0) ? ops.default_timeout_s : DEOS_CAL_DEFAULT_TIMEOUT_S);
    int64_t deadline = k_uptime_get() + ((int64_t)eff_timeout_s * 1000LL);

    k_mutex_lock(&cal_lock, K_FOREVER);
    nc->cal_state       = (start_res == DEOS_CAL_STEP_WAITING) ?
                          DEOS_CAL_STATE_WAITING_OPERATOR : DEOS_CAL_STATE_IN_PROGRESS;
    nc->active_routine  = req.routine_id;
    nc->active_flags    = req.flags;
    nc->progress_pct    = 0;
    nc->step_id         = 0;
    nc->last_fault_id   = 0;
    nc->active_slot_idx = slot_idx;
    nc->deadline_ms     = deadline;
    atomic_inc(&active_cal_count);
    k_mutex_unlock(&cal_lock);

    LOG_INF("CAL_START %s on %s (timeout=%us, flags=0x%02X)",
            deos_cal_routine_name(req.routine_id), deos_node_name(local_node),
            eff_timeout_s, req.flags);

    deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                             DEOS_CMD_CAL_STATUS);
    return DEOS_RESULT_SUCCESS;
}

static deos_result_t handle_cal_abort(const deos_message_t *msg,
                                      uint8_t *out_resp_buf,
                                      uint8_t *out_resp_len,
                                      void *user_data)
{
    ARG_UNUSED(out_resp_buf);
    ARG_UNUSED(out_resp_len);
    ARG_UNUSED(user_data);

    deos_cal_abort_for_node(msg->destination);
    return DEOS_RESULT_SUCCESS;
}

static deos_result_t handle_cal_status(const deos_message_t *req,
                                       uint8_t *out_buf,
                                       uint8_t *out_len,
                                       void *user_data)
{
    ARG_UNUSED(user_data);

    struct deos_calibration_status_payload status;
    if (deos_cal_get_status_for_node(req->destination, &status) != 0) {
        return DEOS_RESULT_INTERNAL_ERROR;
    }
    memcpy(out_buf, &status, sizeof(status));
    *out_len = (uint8_t)sizeof(status);
    return DEOS_RESULT_SUCCESS;
}

static deos_result_t handle_cal_save_result(const deos_message_t *msg,
                                            uint8_t *out_resp_buf,
                                            uint8_t *out_resp_len,
                                            void *user_data)
{
    ARG_UNUSED(out_resp_buf);
    ARG_UNUSED(out_resp_len);
    ARG_UNUSED(user_data);

    deos_node_id_t local_node = msg->destination;
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    uint8_t target_routine = 0x00;
    if (msg->payload_len == sizeof(struct deos_calibration_save_payload)) {
        target_routine = msg->payload[0];
    } else if (msg->payload_len != 0) {
        return DEOS_RESULT_INVALID_PARAMETER;
    }

    deos_cal_routine_ops_t ops;
    void *routine_ctx = NULL;

    k_mutex_lock(&cal_lock, K_FOREVER);
    struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];

    if (nc->cal_state != DEOS_CAL_STATE_COMPLETED_UNSAVED) {
        k_mutex_unlock(&cal_lock);
        return DEOS_RESULT_NOT_READY;
    }

    if ((nc->active_flags & DEOS_CAL_FLAG_DRY_RUN) != 0) {
        k_mutex_unlock(&cal_lock);
        return DEOS_RESULT_NOT_ALLOWED;
    }

    if (target_routine != 0x00 && target_routine != nc->active_routine) {
        k_mutex_unlock(&cal_lock);
        return DEOS_RESULT_INVALID_PARAMETER;
    }

    int slot_idx = nc->active_slot_idx;
    if (slot_idx < 0 || slot_idx >= DEOS_MAX_CAL_ROUTINES || !nc->routines[slot_idx].in_use) {
        k_mutex_unlock(&cal_lock);
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    ops         = nc->routines[slot_idx].ops;
    routine_ctx = nc->routines[slot_idx].ctx;
    k_mutex_unlock(&cal_lock);

    if (ops.save == NULL) {
        return DEOS_RESULT_UNSUPPORTED;
    }

    int ret = ops.save(routine_ctx);
    if (ret != 0) {
        k_mutex_lock(&cal_lock, K_FOREVER);
        nc->cal_state     = DEOS_CAL_STATE_FAILED;
        nc->last_fault_id = DEOS_FAULT_CAL_STORAGE_ERROR;
        k_mutex_unlock(&cal_lock);

        deos_fault_raise_for_node(local_node, DEOS_FAULT_CAL_STORAGE_ERROR,
                                  DEOS_FAULT_SEVERITY_ERROR);
        deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                 DEOS_CMD_CAL_STATUS);
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    k_mutex_lock(&cal_lock, K_FOREVER);
    nc->cal_state     = DEOS_CAL_STATE_SAVED;
    nc->last_fault_id = 0;
    nc->valid_mask   |= ops.valid_bit;
    k_mutex_unlock(&cal_lock);

    LOG_INF("CAL_SAVE_RESULT %s saved on %s",
            deos_cal_routine_name(ops.routine_id), deos_node_name(local_node));

    deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                             DEOS_CMD_CAL_STATUS);
    return DEOS_RESULT_SUCCESS;
}

static deos_result_t handle_cal_clear_result(const deos_message_t *msg,
                                             uint8_t *out_resp_buf,
                                             uint8_t *out_resp_len,
                                             void *user_data)
{
    ARG_UNUSED(out_resp_buf);
    ARG_UNUSED(out_resp_len);
    ARG_UNUSED(user_data);

    deos_node_id_t local_node = msg->destination;
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    uint8_t target_routine = 0x00;
    if (msg->payload_len == sizeof(struct deos_calibration_save_payload)) {
        target_routine = msg->payload[0];
    } else if (msg->payload_len != 0) {
        return DEOS_RESULT_INVALID_PARAMETER;
    }

    struct deos_cal_routine_slot to_clear[DEOS_MAX_CAL_ROUTINES];
    int clear_count = 0;

    k_mutex_lock(&cal_lock, K_FOREVER);
    struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];

    if (is_state_active(nc->cal_state)) {
        k_mutex_unlock(&cal_lock);
        return DEOS_RESULT_BUSY;
    }

    for (int i = 0; i < DEOS_MAX_CAL_ROUTINES; i++) {
        if (!nc->routines[i].in_use) {
            continue;
        }
        if (target_routine == 0x00 || nc->routines[i].ops.routine_id == target_routine) {
            to_clear[clear_count++] = nc->routines[i];
        }
    }
    k_mutex_unlock(&cal_lock);

    if (clear_count == 0) {
        return DEOS_RESULT_UNSUPPORTED;
    }

    int err = 0;
    uint16_t cleared_bits = 0;
    for (int i = 0; i < clear_count; i++) {
        if (to_clear[i].ops.clear != NULL) {
            if (to_clear[i].ops.clear(to_clear[i].ctx) == 0) {
                cleared_bits |= to_clear[i].ops.valid_bit;
            } else {
                err = -EIO;
            }
        } else {
            cleared_bits |= to_clear[i].ops.valid_bit;
        }
    }

    k_mutex_lock(&cal_lock, K_FOREVER);
    nc->valid_mask &= (uint16_t)(~cleared_bits);
    if (err == 0 && (target_routine == 0x00 || target_routine == nc->active_routine)) {
        nc->cal_state    = DEOS_CAL_STATE_IDLE;
        nc->progress_pct = 0;
    }
    k_mutex_unlock(&cal_lock);

    if (err != 0) {
        deos_fault_raise_for_node(local_node, DEOS_FAULT_CAL_STORAGE_ERROR,
                                  DEOS_FAULT_SEVERITY_ERROR);
        return DEOS_RESULT_INTERNAL_ERROR;
    }

    deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                             DEOS_CMD_CAL_STATUS);
    return DEOS_RESULT_SUCCESS;
}

int deos_cal_init(void)
{
    k_mutex_init(&cal_lock);
    memset(node_ctxs, 0, sizeof(node_ctxs));
    for (int i = 0; i < DEOS_MAX_LOCAL_NODES; i++) {
        node_ctxs[i].active_slot_idx = -1;
    }
    atomic_set(&active_cal_count, 0);
    LOG_DBG("Calibration engine initialized");
    return 0;
}

int deos_cal_register_routine_for_node(deos_node_id_t local_node,
                                       const deos_cal_routine_ops_t *ops,
                                       void *ctx)
{
    if (!ops || !ops->start) {
        return -EINVAL;
    }

    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return -EPERM;
    }

    bool need_register_handlers = false;

    k_mutex_lock(&cal_lock, K_FOREVER);
    struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];

    if (find_routine_slot_locked(nc, ops->routine_id) >= 0) {
        k_mutex_unlock(&cal_lock);
        return -EEXIST;
    }

    int free_slot = -1;
    for (int i = 0; i < DEOS_MAX_CAL_ROUTINES; i++) {
        if (!nc->routines[i].in_use) {
            free_slot = i;
            break;
        }
    }

    if (free_slot < 0) {
        k_mutex_unlock(&cal_lock);
        return -ENOSPC;
    }

    nc->routines[free_slot].in_use = true;
    nc->routines[free_slot].ops    = *ops;
    nc->routines[free_slot].ctx    = ctx;

    if (!nc->handlers_registered) {
        nc->handlers_registered = true;
        need_register_handlers = true;
    }
    k_mutex_unlock(&cal_lock);

    if (need_register_handlers) {
        deos_register_telemetry_handler_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                 DEOS_CMD_CAL_STATUS, handle_cal_status, NULL);
        deos_register_command_handler_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                               DEOS_CMD_CAL_START, handle_cal_start, NULL);
        deos_register_command_handler_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                               DEOS_CMD_CAL_ABORT, handle_cal_abort, NULL);
        deos_register_command_handler_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                               DEOS_CMD_CAL_SAVE_RESULT, handle_cal_save_result, NULL);
        deos_register_command_handler_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                               DEOS_CMD_CAL_CLEAR_RESULT, handle_cal_clear_result, NULL);
    }

    LOG_INF("Registered cal routine %s (0x%02X) for %s",
            deos_cal_routine_name(ops->routine_id), ops->routine_id, deos_node_name(local_node));
    return 0;
}

int deos_cal_register_routine(const deos_cal_routine_ops_t *ops, void *ctx)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_cal_register_routine_for_node(cfg->node_id, ops, ctx);
}

int deos_cal_set_state_provider_for_node(deos_node_id_t local_node,
                                         deos_cal_state_fn_t state_fn,
                                         void *ctx)
{
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return -EPERM;
    }
    k_mutex_lock(&cal_lock, K_FOREVER);
    node_ctxs[node_idx].state_fn  = state_fn;
    node_ctxs[node_idx].state_ctx = ctx;
    k_mutex_unlock(&cal_lock);
    return 0;
}

int deos_cal_set_state_provider(deos_cal_state_fn_t state_fn, void *ctx)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_cal_set_state_provider_for_node(cfg->node_id, state_fn, ctx);
}

int deos_cal_set_valid_mask_for_node(deos_node_id_t local_node, uint16_t valid_mask)
{
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return -EPERM;
    }
    k_mutex_lock(&cal_lock, K_FOREVER);
    node_ctxs[node_idx].valid_mask = valid_mask;
    k_mutex_unlock(&cal_lock);
    return 0;
}

int deos_cal_set_valid_mask(uint16_t valid_mask)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_cal_set_valid_mask_for_node(cfg->node_id, valid_mask);
}

void deos_cal_abort_for_node(deos_node_id_t local_node)
{
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return;
    }

    void (*abort_fn)(void *) = NULL;
    void *routine_ctx = NULL;
    uint8_t routine_id = 0;
    bool was_active = false;

    k_mutex_lock(&cal_lock, K_FOREVER);
    struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];
    if (is_state_active(nc->cal_state)) {
        was_active = true;
        routine_id = nc->active_routine;
        if (nc->active_slot_idx >= 0 && nc->active_slot_idx < DEOS_MAX_CAL_ROUTINES &&
            nc->routines[nc->active_slot_idx].in_use) {
            abort_fn    = nc->routines[nc->active_slot_idx].ops.abort;
            routine_ctx = nc->routines[nc->active_slot_idx].ctx;
        }
        nc->cal_state       = DEOS_CAL_STATE_ABORTED;
        nc->active_slot_idx = -1;
        atomic_dec(&active_cal_count);
    }
    k_mutex_unlock(&cal_lock);

    if (was_active) {
        if (abort_fn != NULL) {
            abort_fn(routine_ctx);
        }
        LOG_WRN("Calibration %s aborted on %s",
                deos_cal_routine_name(routine_id), deos_node_name(local_node));
        deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                 DEOS_CMD_CAL_STATUS);
    }
}

void deos_cal_abort_all(void)
{
    deos_node_id_t nodes[DEOS_MAX_LOCAL_NODES];
    int count = deos_get_local_nodes(nodes, DEOS_MAX_LOCAL_NODES);
    for (int i = 0; i < count; i++) {
        deos_cal_abort_for_node(nodes[i]);
    }
}

void deos_cal_tick(void)
{
    /* Fast path: O(1) lockless return when no calibration is running */
    if (atomic_get(&active_cal_count) <= 0) {
        return;
    }

    deos_node_id_t nodes[DEOS_MAX_LOCAL_NODES];
    int count = deos_get_local_nodes(nodes, DEOS_MAX_LOCAL_NODES);
    int64_t now_ms = k_uptime_get();

    for (int i = 0; i < count; i++) {
        deos_node_id_t local_node = nodes[i];
        int node_idx = deos_get_local_node_index(local_node);
        if (node_idx < 0) {
            continue;
        }

        deos_cal_routine_ops_t ops;
        void *routine_ctx = NULL;
        uint8_t flags = 0;
        uint8_t prev_progress = 0;
        uint8_t prev_step = 0;
        deos_cal_state_t prev_state = DEOS_CAL_STATE_IDLE;
        bool timed_out = false;
        bool active = false;

        k_mutex_lock(&cal_lock, K_FOREVER);
        struct deos_cal_node_ctx *nc = &node_ctxs[node_idx];
        if (is_state_active(nc->cal_state) &&
            nc->active_slot_idx >= 0 && nc->active_slot_idx < DEOS_MAX_CAL_ROUTINES &&
            nc->routines[nc->active_slot_idx].in_use) {
            active        = true;
            ops           = nc->routines[nc->active_slot_idx].ops;
            routine_ctx   = nc->routines[nc->active_slot_idx].ctx;
            flags         = nc->active_flags;
            prev_progress = nc->progress_pct;
            prev_step     = nc->step_id;
            prev_state    = nc->cal_state;
            if (now_ms >= nc->deadline_ms) {
                timed_out = true;
                nc->cal_state       = DEOS_CAL_STATE_FAILED;
                nc->last_fault_id   = DEOS_FAULT_CAL_TIMEOUT;
                nc->active_slot_idx = -1;
                atomic_dec(&active_cal_count);
            }
        }
        k_mutex_unlock(&cal_lock);

        if (!active) {
            continue;
        }

        if (timed_out) {
            if (ops.abort != NULL) {
                ops.abort(routine_ctx);
            }
            LOG_ERR("Calibration %s timed out on %s",
                    deos_cal_routine_name(ops.routine_id), deos_node_name(local_node));
            deos_fault_raise_for_node(local_node, DEOS_FAULT_CAL_TIMEOUT,
                                      DEOS_FAULT_SEVERITY_ERROR);
            deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                     DEOS_CMD_CAL_STATUS);
            continue;
        }

        if (ops.step == NULL) {
            continue;
        }

        uint8_t progress = prev_progress;
        uint8_t step_id  = prev_step;
        uint16_t fault_id = 0;
        int res = ops.step(&progress, &step_id, &fault_id, routine_ctx);

        if (res == DEOS_CAL_STEP_RUNNING || res == DEOS_CAL_STEP_WAITING) {
            deos_cal_state_t next_state = (res == DEOS_CAL_STEP_WAITING) ?
                                          DEOS_CAL_STATE_WAITING_OPERATOR : DEOS_CAL_STATE_IN_PROGRESS;
            bool changed = (next_state != prev_state) || (progress != prev_progress) || (step_id != prev_step);
            k_mutex_lock(&cal_lock, K_FOREVER);
            if (is_state_active(nc->cal_state)) {
                nc->cal_state    = next_state;
                nc->progress_pct = progress;
                nc->step_id      = step_id;
            }
            k_mutex_unlock(&cal_lock);

            if (changed) {
                deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                         DEOS_CMD_CAL_STATUS);
            }
        } else if (res == DEOS_CAL_STEP_DONE) {
            bool do_auto_save = ((flags & DEOS_CAL_FLAG_AUTO_SAVE) != 0) &&
                                ((flags & DEOS_CAL_FLAG_DRY_RUN) == 0);
            deos_cal_state_t final_state = DEOS_CAL_STATE_COMPLETED_UNSAVED;
            uint16_t save_fault = 0;

            if (do_auto_save && ops.save != NULL) {
                if (ops.save(routine_ctx) == 0) {
                    final_state = DEOS_CAL_STATE_SAVED;
                } else {
                    final_state = DEOS_CAL_STATE_FAILED;
                    save_fault  = DEOS_FAULT_CAL_STORAGE_ERROR;
                }
            }

            k_mutex_lock(&cal_lock, K_FOREVER);
            if (is_state_active(nc->cal_state)) {
                nc->cal_state     = final_state;
                nc->progress_pct  = (final_state == DEOS_CAL_STATE_FAILED) ? progress : 100;
                nc->step_id       = step_id;
                nc->last_fault_id = save_fault;
                if (final_state == DEOS_CAL_STATE_SAVED) {
                    nc->valid_mask |= ops.valid_bit;
                }
                atomic_dec(&active_cal_count);
            }
            k_mutex_unlock(&cal_lock);

            if (save_fault != 0) {
                deos_fault_raise_for_node(local_node, save_fault, DEOS_FAULT_SEVERITY_ERROR);
            }
            LOG_INF("Calibration %s finished on %s -> %s",
                    deos_cal_routine_name(ops.routine_id), deos_node_name(local_node),
                    deos_cal_state_name((uint8_t)final_state));
            deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                     DEOS_CMD_CAL_STATUS);
        } else {
            if (fault_id == 0) {
                fault_id = DEOS_FAULT_INTERNAL_SOFTWARE_ERROR;
            }
            k_mutex_lock(&cal_lock, K_FOREVER);
            if (is_state_active(nc->cal_state)) {
                nc->cal_state       = DEOS_CAL_STATE_FAILED;
                nc->last_fault_id   = fault_id;
                nc->active_slot_idx = -1;
                atomic_dec(&active_cal_count);
            }
            k_mutex_unlock(&cal_lock);

            LOG_ERR("Calibration %s failed on %s (fault 0x%04X: %s)",
                    deos_cal_routine_name(ops.routine_id), deos_node_name(local_node),
                    fault_id, deos_fault_name(fault_id));
            deos_fault_raise_for_node(local_node, fault_id, DEOS_FAULT_SEVERITY_ERROR);
            deos_subscription_notify_change_for_node(local_node, DEOS_SERVICE_CALIBRATION,
                                                     DEOS_CMD_CAL_STATUS);
        }
    }
}

int deos_cal_get_status_for_node(deos_node_id_t local_node,
                                 struct deos_calibration_status_payload *out_status)
{
    if (!out_status) {
        return -EINVAL;
    }
    int node_idx = deos_get_local_node_index(local_node);
    if (node_idx < 0) {
        return -EPERM;
    }
    k_mutex_lock(&cal_lock, K_FOREVER);
    encode_status_locked(&node_ctxs[node_idx], out_status);
    k_mutex_unlock(&cal_lock);
    return 0;
}

int deos_cal_get_status(struct deos_calibration_status_payload *out_status)
{
    const struct deos_config *cfg = deos_get_config();
    if (!cfg) {
        return -ENODEV;
    }
    return deos_cal_get_status_for_node(cfg->node_id, out_status);
}
