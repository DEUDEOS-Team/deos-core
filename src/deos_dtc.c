#include <deos/deos.h>
#include <deos/deos_dtc.h>
#include <deos/deos_frame.h>
#include "deos_internal.h"
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_dtc, LOG_LEVEL_INF);

#define DEOS_DTC_LOG_THROTTLE_MS    5000U
#define DEOS_DTC_DUMP_INTERVAL_MS   50U
#define DEOS_DTC_BOOT_FLUSH_DELAY_MS 300U
#define DEOS_DTC_BOOT_FLUSH_STEP_MS  50U
#define DEOS_DTC_EMIT_GUARD_SLOTS    4U

struct deos_dtc_slot {
    deos_dtc_record_t rec;
    bool     event_pending;
    uint32_t last_log_ms;
    uint16_t suppressed_log_count;
};

/*
 * DTC Transfer Context for DEOS_CMD_DIAG_DTC (REQUEST -> RESPONSE stream)
 */
struct deos_dtc_transfer {
    bool active;
    deos_node_id_t destination;
    size_t current_index;
    struct k_work_delayable work;
};

struct deos_dtc_context {
    deos_node_id_t node_id;
    struct deos_dtc_slot slots[DEOS_MAX_DTC_RECORDS];
    struct k_mutex mutex;
    struct deos_dtc_transfer transfer_ctx;
};

static struct deos_dtc_context dtc_contexts[DEOS_MAX_LOCAL_NODES];
static struct k_mutex event_targets_lock;
static deos_node_id_t event_targets[DEOS_DTC_MAX_EVENT_TARGETS];
static uint8_t event_target_count = 0;

/* Thread-local re-entrancy guard (never drops distinct concurrent threads) */
static struct k_mutex emit_guard_lock;
static k_tid_t active_emit_threads[DEOS_DTC_EMIT_GUARD_SLOTS];

/* Deferred post-start flush for DTCs raised before deos_start() */
static struct k_work_delayable boot_flush_work;

static bool is_transport_tx_self_dtc(uint16_t dtc_id)
{
    switch (dtc_id) {
    case DEOS_DTC_CAN_TX_QUEUE_FULL:
    case DEOS_DTC_CAN_TX_SEND_FAILED:
    case DEOS_DTC_CAN_EMERG_TX_QUEUE_FULL:
    case DEOS_DTC_CAN_BUS_OFF:
    case DEOS_DTC_GW_FD_BUS_OFF:
    case DEOS_DTC_GW_CAN_BUS_OFF:
    case DEOS_DTC_LORA_TX_QUEUE_FULL:
    case DEOS_DTC_LORA_UART_HW_ERR:
    case DEOS_DTC_ETH_TX_QUEUE_FULL:
    case DEOS_DTC_ETH_TX_SEND_FAILED:
    case DEOS_DTC_ROUTER_EMERGENCY_TX_FAILED:
        return true;
    default:
        return false;
    }
}

static deos_priority_t priority_for_severity(uint8_t severity)
{
    switch (severity) {
    case DEOS_DTC_SEVERITY_CRITICAL:
        return DEOS_PRIO_EMERGENCY;
    case DEOS_DTC_SEVERITY_ERROR:
        return DEOS_PRIO_STATUS;
    case DEOS_DTC_SEVERITY_WARNING:
        return DEOS_PRIO_LOW;
    case DEOS_DTC_SEVERITY_INFO:
    default:
        return DEOS_PRIO_BACKGROUND;
    }
}

static void encode_dtc_record(const deos_dtc_record_t *record, uint8_t payload[10])
{
    deos_put_u16_le(&payload[0], record->dtc_id);
    payload[2] = record->severity;
    payload[3] = record->state;
    deos_put_u16_le(&payload[4], record->occurrence_count);
    deos_put_u32_le(&payload[6], record->last_occurrence_ms);
}

static int acquire_emit_guard(k_tid_t tid)
{
    int slot = -1;
    k_mutex_lock(&emit_guard_lock, K_FOREVER);
    for (int i = 0; i < (int)DEOS_DTC_EMIT_GUARD_SLOTS; i++) {
        if (active_emit_threads[i] == tid) {
            /* Same thread re-entering emit_dtc_event(): prevent recursion */
            k_mutex_unlock(&emit_guard_lock);
            return -EALREADY;
        }
        if (active_emit_threads[i] == NULL && slot < 0) {
            slot = i;
        }
    }
    if (slot >= 0) {
        active_emit_threads[slot] = tid;
    }
    k_mutex_unlock(&emit_guard_lock);
    return slot;
}

static void release_emit_guard(int slot)
{
    if (slot < 0 || slot >= (int)DEOS_DTC_EMIT_GUARD_SLOTS) {
        return;
    }
    k_mutex_lock(&emit_guard_lock, K_FOREVER);
    active_emit_threads[slot] = NULL;
    k_mutex_unlock(&emit_guard_lock);
}

static void emit_dtc_event(deos_node_id_t source_node, const deos_dtc_record_t *record)
{
    if (!record || !deos_is_started() || is_transport_tx_self_dtc(record->dtc_id)) {
        return;
    }

    k_tid_t self = k_current_get();
    int guard_slot = acquire_emit_guard(self);
    if (guard_slot < 0) {
        return;
    }

    deos_node_id_t targets[DEOS_DTC_MAX_EVENT_TARGETS];
    uint8_t count = 0;

    k_mutex_lock(&event_targets_lock, K_FOREVER);
    count = event_target_count;
    if (count > 0U) {
        memcpy(targets, event_targets, count * sizeof(deos_node_id_t));
    }
    k_mutex_unlock(&event_targets_lock);

    if (count > 0U) {
        uint8_t payload[10] = {0};
        encode_dtc_record(record, payload);

        deos_priority_t prio = priority_for_severity(record->severity);

        for (uint8_t i = 0U; i < count; i++) {
            deos_node_id_t dst = targets[i];
            if (dst == DEOS_NODE_INVALID ||
                dst == DEOS_NODE_CAN_BROADCAST ||
                dst == DEOS_NODE_GLOBAL_BROADCAST ||
                dst == source_node) {
                continue;
            }
            int ret = deos_send_from_node(source_node, dst, prio,
                                          DEOS_CLASS_EVENT,
                                          DEOS_SERVICE_DIAGNOSTIC,
                                          DEOS_CMD_DIAG_DTC,
                                          payload, sizeof(payload));
            if (ret != 0) {
                LOG_WRN("Failed to push DTC EVENT (0x%04X) from 0x%02X to 0x%02X: %d",
                        record->dtc_id, source_node, dst, ret);
            }
        }
    }

    release_emit_guard(guard_slot);
}

static void log_dtc_raise(deos_node_id_t node_id, uint16_t dtc_id,
                          deos_dtc_severity_t severity,
                          bool immediate, uint16_t repeated, uint16_t total)
{
    if (immediate) {
        if (severity >= DEOS_DTC_SEVERITY_ERROR) {
            LOG_ERR("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s | total=%u",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), total);
        } else if (severity == DEOS_DTC_SEVERITY_WARNING) {
            LOG_WRN("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s | total=%u",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), total);
        } else {
            LOG_INF("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s | total=%u",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), total);
        }
    } else {
        if (severity >= DEOS_DTC_SEVERITY_ERROR) {
            LOG_ERR("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s (repeated +%u, total=%u)",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), repeated, total);
        } else if (severity == DEOS_DTC_SEVERITY_WARNING) {
            LOG_WRN("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s (repeated +%u, total=%u)",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), repeated, total);
        } else {
            LOG_INF("[DTC] Node: %s (0x%02X) | %s (0x%04X) | Sev: %s (repeated +%u, total=%u)",
                    deos_node_name(node_id), node_id,
                    deos_dtc_name(dtc_id), dtc_id,
                    deos_dtc_severity_name(severity), repeated, total);
        }
    }
}

static struct deos_dtc_context *get_dtc_context(deos_node_id_t node_id)
{
    int idx = deos_get_local_node_index(node_id);
    if (idx < 0) {
        return NULL;
    }

    dtc_contexts[idx].node_id = node_id;
    return &dtc_contexts[idx];
}

static int find_eviction_victim_locked(const struct deos_dtc_context *ctx,
                                       deos_dtc_severity_t incoming_sev)
{
    /* Pass 1: oldest, lowest-severity INACTIVE slot */
    int victim = -1;
    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        const deos_dtc_record_t *r = &ctx->slots[i].rec;
        if (r->state != DEOS_DTC_STATE_INACTIVE) {
            continue;
        }
        if (victim < 0) {
            victim = i;
        } else {
            const deos_dtc_record_t *v = &ctx->slots[victim].rec;
            if (r->severity < v->severity ||
                (r->severity == v->severity && r->last_occurrence_ms < v->last_occurrence_ms)) {
                victim = i;
            }
        }
    }
    if (victim >= 0) {
        return victim;
    }

    /* Pass 2: oldest, lowest-severity active/latched slot strictly below incoming_sev */
    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        const deos_dtc_record_t *r = &ctx->slots[i].rec;
        if (r->severity >= incoming_sev) {
            continue;
        }
        if (victim < 0) {
            victim = i;
        } else {
            const deos_dtc_record_t *v = &ctx->slots[victim].rec;
            if (r->severity < v->severity ||
                (r->severity == v->severity && r->last_occurrence_ms < v->last_occurrence_ms)) {
                victim = i;
            }
        }
    }
    return victim;
}

/* Standard v2.0 RESPONSE frame: 11 B [result_code (0x00), 10 B deos_dtc_record_payload] */
static void send_dtc_response(const deos_dtc_record_t *record,
                              deos_node_id_t source_node,
                              deos_node_id_t destination)
{
    uint8_t payload[11] = {0};
    payload[0] = (uint8_t)DEOS_RESULT_SUCCESS;
    encode_dtc_record(record, &payload[1]);

    int ret = deos_send_from_node(
        source_node,
        destination,
        DEOS_PRIO_STATUS,
        DEOS_CLASS_RESPONSE,
        DEOS_SERVICE_DIAGNOSTIC,
        DEOS_CMD_DIAG_DTC,
        payload,
        sizeof(payload));

    if (ret != 0) {
        LOG_WRN("Failed to send DTC response from 0x%02X to 0x%02X: %d",
                source_node, destination, ret);
    }
}

static void dtc_transfer_work_handler(struct k_work *work)
{
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct deos_dtc_transfer *tctx = CONTAINER_OF(dwork, struct deos_dtc_transfer, work);
    struct deos_dtc_context *ctx = CONTAINER_OF(tctx, struct deos_dtc_context, transfer_ctx);

    k_mutex_lock(&ctx->mutex, K_FOREVER);

    if (!tctx->active) {
        k_mutex_unlock(&ctx->mutex);
        return;
    }

    bool found = false;
    deos_dtc_record_t record = {0};

    while (tctx->current_index < DEOS_MAX_DTC_RECORDS) {
        if (ctx->slots[tctx->current_index].rec.dtc_id != DEOS_DTC_ID_END_OF_LIST) {
            record = ctx->slots[tctx->current_index].rec;
            tctx->current_index++;
            found = true;
            break;
        }
        tctx->current_index++;
    }

    k_mutex_unlock(&ctx->mutex);

    if (found) {
        send_dtc_response(&record, ctx->node_id, tctx->destination);
        k_work_schedule(&tctx->work, K_MSEC(DEOS_DTC_DUMP_INTERVAL_MS));
    } else {
        /* End of list sentinel: [0x00 (SUCCESS), 0x0000 (END_OF_LIST), 0...] */
        deos_dtc_record_t end_record = {
            .dtc_id = DEOS_DTC_ID_END_OF_LIST,
            .severity = 0,
            .state = 0,
            .occurrence_count = 0,
            .last_occurrence_ms = 0
        };
        send_dtc_response(&end_record, ctx->node_id, tctx->destination);

        k_mutex_lock(&ctx->mutex, K_FOREVER);
        tctx->active = false;
        k_mutex_unlock(&ctx->mutex);
    }
}

static void boot_flush_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    if (!deos_is_started()) {
        return;
    }

    deos_node_id_t src_node = DEOS_NODE_INVALID;
    deos_dtc_record_t pending_rec = {0};
    bool found = false;
    bool more = false;

    for (int i = 0; i < DEOS_MAX_LOCAL_NODES; i++) {
        struct deos_dtc_context *ctx = &dtc_contexts[i];
        k_mutex_lock(&ctx->mutex, K_FOREVER);
        for (int j = 0; j < DEOS_MAX_DTC_RECORDS; j++) {
            struct deos_dtc_slot *slot = &ctx->slots[j];
            if (slot->rec.dtc_id != DEOS_DTC_ID_END_OF_LIST && slot->event_pending) {
                if (!found) {
                    slot->event_pending = false;
                    src_node = ctx->node_id;
                    pending_rec = slot->rec;
                    found = true;
                } else {
                    more = true;
                    break;
                }
            }
        }
        k_mutex_unlock(&ctx->mutex);
        if (more) {
            break;
        }
    }

    if (found && src_node != DEOS_NODE_INVALID) {
        emit_dtc_event(src_node, &pending_rec);
    }

    if (more) {
        k_work_schedule(&boot_flush_work, K_MSEC(DEOS_DTC_BOOT_FLUSH_STEP_MS));
    }
}

int deos_dtc_init(void)
{
    k_mutex_init(&event_targets_lock);
    k_mutex_init(&emit_guard_lock);
    event_target_count = 0;
    memset(event_targets, 0, sizeof(event_targets));
    memset(active_emit_threads, 0, sizeof(active_emit_threads));
    k_work_init_delayable(&boot_flush_work, boot_flush_work_handler);

    for (int i = 0; i < DEOS_MAX_LOCAL_NODES; i++) {
        k_mutex_init(&dtc_contexts[i].mutex);
        dtc_contexts[i].node_id = DEOS_NODE_INVALID;
        memset(dtc_contexts[i].slots, 0, sizeof(dtc_contexts[i].slots));
        dtc_contexts[i].transfer_ctx.active = false;
        k_work_init_delayable(&dtc_contexts[i].transfer_ctx.work, dtc_transfer_work_handler);
    }

    LOG_DBG("DTC management initialized for multiple nodes");
    return 0;
}

void deos_dtc_on_started(void)
{
    k_work_schedule(&boot_flush_work, K_MSEC(DEOS_DTC_BOOT_FLUSH_DELAY_MS));
}

int deos_dtc_add_event_target(deos_node_id_t target_node)
{
    if (target_node == DEOS_NODE_INVALID ||
        target_node == DEOS_NODE_CAN_BROADCAST ||
        target_node == DEOS_NODE_GLOBAL_BROADCAST) {
        return -EINVAL;
    }

    k_mutex_lock(&event_targets_lock, K_FOREVER);

    for (uint8_t i = 0U; i < event_target_count; i++) {
        if (event_targets[i] == target_node) {
            k_mutex_unlock(&event_targets_lock);
            return 0;
        }
    }

    if (event_target_count >= DEOS_DTC_MAX_EVENT_TARGETS) {
        k_mutex_unlock(&event_targets_lock);
        return -ENOSPC;
    }

    event_targets[event_target_count++] = target_node;
    k_mutex_unlock(&event_targets_lock);
    return 0;
}

int deos_dtc_clear_event_targets(void)
{
    k_mutex_lock(&event_targets_lock, K_FOREVER);
    event_target_count = 0;
    memset(event_targets, 0, sizeof(event_targets));
    k_mutex_unlock(&event_targets_lock);
    return 0;
}

int deos_dtc_raise_for_node(deos_node_id_t local_node, uint16_t dtc_id, deos_dtc_severity_t severity)
{
    if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
        return -EINVAL;
    }

    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return -EPERM;
    }

    k_mutex_lock(&ctx->mutex, K_FOREVER);

    int free_slot = -1;
    bool found = false;
    bool should_emit_event = false;
    bool should_log = false;
    bool log_immediate = false;
    uint16_t log_repeated = 0;
    uint16_t log_total = 0;
    deos_dtc_severity_t effective_sev = severity;
    deos_dtc_record_t event_rec = {0};
    const bool started = deos_is_started();
    const uint32_t now = k_uptime_get_32();

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        struct deos_dtc_slot *slot = &ctx->slots[i];
        if (slot->rec.dtc_id == dtc_id) {
            uint8_t prev_state = slot->rec.state;
            uint8_t prev_sev = slot->rec.severity;

            if (prev_state == DEOS_DTC_STATE_INACTIVE) {
                /* Re-activation takes the new severity */
                slot->rec.state = DEOS_DTC_STATE_ACTIVE;
                slot->rec.severity = (uint8_t)severity;
            } else {
                /* Never downgrade severity while ACTIVE or LATCHED */
                if ((uint8_t)severity > prev_sev) {
                    slot->rec.severity = (uint8_t)severity;
                }
            }
            effective_sev = (deos_dtc_severity_t)slot->rec.severity;

            if (slot->rec.occurrence_count < UINT16_MAX) {
                slot->rec.occurrence_count++;
            }
            slot->rec.last_occurrence_ms = now;
            log_total = slot->rec.occurrence_count;

            bool transitioned = (prev_state == DEOS_DTC_STATE_INACTIVE) ||
                                ((uint8_t)severity > prev_sev);
            if (transitioned) {
                should_log = true;
                log_immediate = true;
                slot->last_log_ms = now;
                slot->suppressed_log_count = 0;

                if (!is_transport_tx_self_dtc(dtc_id)) {
                    if (started) {
                        should_emit_event = true;
                        event_rec = slot->rec;
                        slot->event_pending = false;
                    } else {
                        slot->event_pending = true;
                    }
                }
            } else {
                slot->suppressed_log_count++;
                if ((uint32_t)(now - slot->last_log_ms) >= DEOS_DTC_LOG_THROTTLE_MS) {
                    should_log = true;
                    log_immediate = false;
                    log_repeated = slot->suppressed_log_count;
                    slot->suppressed_log_count = 0;
                    slot->last_log_ms = now;
                }
            }
            found = true;
            break;
        } else if (slot->rec.dtc_id == DEOS_DTC_ID_END_OF_LIST && free_slot == -1) {
            free_slot = i;
        }
    }

    bool table_full_no_victim = false;
    if (!found) {
        int target_slot = free_slot;
        if (target_slot == -1) {
            target_slot = find_eviction_victim_locked(ctx, severity);
        }

        if (target_slot == -1) {
            /* All 32 slots are ACTIVE/LATCHED at >= incoming severity */
            table_full_no_victim = true;
        } else {
            struct deos_dtc_slot *slot = &ctx->slots[target_slot];
            slot->rec.dtc_id = dtc_id;
            slot->rec.state = DEOS_DTC_STATE_ACTIVE;
            slot->rec.severity = (uint8_t)severity;
            slot->rec.occurrence_count = 1;
            slot->rec.last_occurrence_ms = now;
            slot->last_log_ms = now;
            slot->suppressed_log_count = 0;

            should_log = true;
            log_immediate = true;
            log_total = 1;
            effective_sev = severity;

            if (!is_transport_tx_self_dtc(dtc_id)) {
                if (started) {
                    should_emit_event = true;
                    event_rec = slot->rec;
                    slot->event_pending = false;
                } else {
                    slot->event_pending = true;
                }
            }
        }
    }

    k_mutex_unlock(&ctx->mutex);

    if (table_full_no_victim) {
        LOG_ERR("[DTC] Table full — cannot store %s (0x%04X, Sev: %s) on Node 0x%02X",
                deos_dtc_name(dtc_id), dtc_id, deos_dtc_severity_name(severity), local_node);
        /* Still escalate CRITICAL even when the table is full */
        if (severity == DEOS_DTC_SEVERITY_CRITICAL) {
            deos_state_on_critical_fault(local_node, dtc_id);
        }
        return -ENOSPC;
    }

    if (should_log) {
        log_dtc_raise(local_node, dtc_id, effective_sev, log_immediate, log_repeated, log_total);
    }

    /* Deadlock guard: trigger state transition & emergency broadcast ONLY after unlocking */
    if (severity == DEOS_DTC_SEVERITY_CRITICAL) {
        deos_state_on_critical_fault(local_node, dtc_id);
    }

    /* Push unsolicited DTC EVENT (DEOS_CMD_DIAG_DTC, 10 B) on new/transition/escalation */
    if (should_emit_event) {
        emit_dtc_event(local_node, &event_rec);
    }
    return 0;
}

int deos_dtc_set_inactive_for_node(deos_node_id_t local_node, uint16_t dtc_id)
{
    if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
        return -EINVAL;
    }

    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return -EPERM;
    }

    int ret = -ENOENT;
    bool should_emit_event = false;
    deos_dtc_record_t event_rec = {0};
    const bool started = deos_is_started();

    k_mutex_lock(&ctx->mutex, K_FOREVER);

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        struct deos_dtc_slot *slot = &ctx->slots[i];
        if (slot->rec.dtc_id == dtc_id) {
            if (slot->rec.state == DEOS_DTC_STATE_ACTIVE) {
                slot->rec.state = DEOS_DTC_STATE_INACTIVE;
                if (!is_transport_tx_self_dtc(dtc_id)) {
                    if (started) {
                        should_emit_event = true;
                        event_rec = slot->rec;
                        slot->event_pending = false;
                    } else {
                        slot->event_pending = true;
                    }
                }
            }
            ret = 0;
            break;
        }
    }

    k_mutex_unlock(&ctx->mutex);

    if (should_emit_event) {
        emit_dtc_event(local_node, &event_rec);
    }
    return ret;
}

int deos_dtc_latch_for_node(deos_node_id_t local_node, uint16_t dtc_id)
{
    if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
        return -EINVAL;
    }

    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return -EPERM;
    }

    int ret = -ENOENT;
    bool should_emit_event = false;
    deos_dtc_record_t event_rec = {0};
    const bool started = deos_is_started();

    k_mutex_lock(&ctx->mutex, K_FOREVER);

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        struct deos_dtc_slot *slot = &ctx->slots[i];
        if (slot->rec.dtc_id == dtc_id) {
            if (slot->rec.state != DEOS_DTC_STATE_LATCHED) {
                slot->rec.state = DEOS_DTC_STATE_LATCHED;
                if (!is_transport_tx_self_dtc(dtc_id)) {
                    if (started) {
                        should_emit_event = true;
                        event_rec = slot->rec;
                        slot->event_pending = false;
                    } else {
                        slot->event_pending = true;
                    }
                }
            }
            ret = 0;
            break;
        }
    }

    k_mutex_unlock(&ctx->mutex);

    if (should_emit_event) {
        emit_dtc_event(local_node, &event_rec);
    }
    return ret;
}

int deos_dtc_clear_for_node(deos_node_id_t local_node, uint16_t dtc_id)
{
    if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
        return -EINVAL;
    }

    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return -EPERM;
    }

    int ret = -ENOENT;
    k_mutex_lock(&ctx->mutex, K_FOREVER);

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        if (ctx->slots[i].rec.dtc_id == dtc_id) {
            memset(&ctx->slots[i], 0, sizeof(ctx->slots[i]));
            ret = 0;
            break;
        }
    }

    k_mutex_unlock(&ctx->mutex);
    return ret;
}

int deos_dtc_clear_all_for_node(deos_node_id_t local_node)
{
    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return -EPERM;
    }

    k_mutex_lock(&ctx->mutex, K_FOREVER);
    memset(ctx->slots, 0, sizeof(ctx->slots));
    k_mutex_unlock(&ctx->mutex);

    LOG_INF("[Node 0x%02X] All DTCs cleared", local_node);
    return 0;
}

bool deos_dtc_is_active_for_node(deos_node_id_t local_node, uint16_t dtc_id)
{
    if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
        return false;
    }

    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return false;
    }

    bool active = false;
    k_mutex_lock(&ctx->mutex, K_FOREVER);

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        if (ctx->slots[i].rec.dtc_id == dtc_id) {
            if (ctx->slots[i].rec.state == DEOS_DTC_STATE_ACTIVE ||
                ctx->slots[i].rec.state == DEOS_DTC_STATE_LATCHED) {
                active = true;
            }
            break;
        }
    }

    k_mutex_unlock(&ctx->mutex);
    return active;
}

bool deos_dtc_has_active_critical_for_node(deos_node_id_t local_node)
{
    struct deos_dtc_context *ctx = get_dtc_context(local_node);
    if (!ctx) {
        return false;
    }

    bool has_critical = false;
    k_mutex_lock(&ctx->mutex, K_FOREVER);

    for (int i = 0; i < DEOS_MAX_DTC_RECORDS; i++) {
        const deos_dtc_record_t *r = &ctx->slots[i].rec;
        if (r->dtc_id != DEOS_DTC_ID_END_OF_LIST &&
            r->severity == DEOS_DTC_SEVERITY_CRITICAL &&
            (r->state == DEOS_DTC_STATE_ACTIVE ||
             r->state == DEOS_DTC_STATE_LATCHED)) {
            has_critical = true;
            break;
        }
    }

    k_mutex_unlock(&ctx->mutex);
    return has_critical;
}

/*
 * Primary node convenience wrappers
 */
int deos_dtc_raise(uint16_t dtc_id, deos_dtc_severity_t severity)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;
    return deos_dtc_raise_for_node(config->node_id, dtc_id, severity);
}

int deos_dtc_set_inactive(uint16_t dtc_id)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;
    return deos_dtc_set_inactive_for_node(config->node_id, dtc_id);
}

int deos_dtc_latch(uint16_t dtc_id)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;
    return deos_dtc_latch_for_node(config->node_id, dtc_id);
}

int deos_dtc_clear(uint16_t dtc_id)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;
    return deos_dtc_clear_for_node(config->node_id, dtc_id);
}

int deos_dtc_clear_all(void)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;
    return deos_dtc_clear_all_for_node(config->node_id);
}

bool deos_dtc_is_active(uint16_t dtc_id)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return false;
    return deos_dtc_is_active_for_node(config->node_id, dtc_id);
}

bool deos_dtc_has_active_critical(void)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return false;
    return deos_dtc_has_active_critical_for_node(config->node_id);
}

/*
 * Dispatch Handlers
 */
void deos_dtc_handle_get_dtcs(const deos_message_t *msg)
{
    if (!msg ||
        msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
        msg->destination == DEOS_NODE_CAN_BROADCAST) {
        return;
    }

    struct deos_dtc_context *ctx = get_dtc_context(msg->destination);
    if (!ctx) {
        return;
    }

    k_mutex_lock(&ctx->mutex, K_FOREVER);

    if (ctx->transfer_ctx.active) {
        LOG_WRN("[Node 0x%02X] DTC dump requested but transfer already active.", msg->destination);
        k_mutex_unlock(&ctx->mutex);
        deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0);
        return;
    }

    ctx->transfer_ctx.active = true;
    ctx->transfer_ctx.destination = msg->source;
    ctx->transfer_ctx.current_index = 0;

    k_work_schedule(&ctx->transfer_ctx.work, K_NO_WAIT);

    k_mutex_unlock(&ctx->mutex);
}

void deos_dtc_handle_clear_dtcs(const deos_message_t *msg)
{
    if (!msg) {
        return;
    }

    const bool is_broadcast = (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
                               msg->destination == DEOS_NODE_CAN_BROADCAST);

    if (msg->payload_len == 0U) {
        if (is_broadcast) {
            deos_node_id_t nodes[DEOS_MAX_LOCAL_NODES];
            int count = deos_get_local_nodes(nodes, DEOS_MAX_LOCAL_NODES);
            for (int i = 0; i < count; i++) {
                deos_dtc_clear_all_for_node(nodes[i]);
            }
            return;
        }
        LOG_INF("[Node 0x%02X] CLEAR_DTCS (all) requested from 0x%02X",
                msg->destination, msg->source);
        int rc = deos_dtc_clear_all_for_node(msg->destination);
        deos_send_response(msg, (rc == 0) ? DEOS_RESULT_SUCCESS : DEOS_RESULT_INTERNAL_ERROR,
                           NULL, 0);
        return;
    }

    if (msg->payload_len == 2U) {
        uint16_t dtc_id = deos_get_u16_le(msg->payload);
        if (dtc_id == DEOS_DTC_ID_END_OF_LIST) {
            if (!is_broadcast) {
                deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
            }
            return;
        }

        if (is_broadcast) {
            deos_node_id_t nodes[DEOS_MAX_LOCAL_NODES];
            int count = deos_get_local_nodes(nodes, DEOS_MAX_LOCAL_NODES);
            for (int i = 0; i < count; i++) {
                deos_dtc_clear_for_node(nodes[i], dtc_id);
            }
            return;
        }

        LOG_INF("[Node 0x%02X] CLEAR_DTCS (0x%04X %s) requested from 0x%02X",
                msg->destination, dtc_id, deos_dtc_name(dtc_id), msg->source);
        int rc = deos_dtc_clear_for_node(msg->destination, dtc_id);
        /* Clearing an absent DTC is idempotent success */
        deos_result_t res = (rc == 0 || rc == -ENOENT)
                                ? DEOS_RESULT_SUCCESS
                                : DEOS_RESULT_INTERNAL_ERROR;
        deos_send_response(msg, res, NULL, 0);
        return;
    }

    if (!is_broadcast) {
        deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
    }
}
