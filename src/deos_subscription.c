#include <deos/deos.h>
#include <deos/deos_fault.h>
#include "deos_internal.h"
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_sub, LOG_LEVEL_INF);

#define DEOS_SUB_ON_CHANGE_POLL_MS   50
#define DEOS_SUB_MAX_ACTIVE_THREADS  4

struct deos_subscription_entry {
    bool in_use;
    deos_node_id_t local_node;
    deos_node_id_t subscriber_node;
    deos_service_id_t service;
    uint8_t command;
    uint16_t interval_ms;
    int64_t last_sent_ms;
    int64_t expire_time_ms;
    uint32_t last_hash;
    bool has_last_hash;
};

struct deos_sub_thread_ctx {
    bool in_use;
    k_tid_t tid;
    uint8_t depth;
};

static struct deos_subscription_entry sub_table[DEOS_MAX_SUBSCRIPTIONS];
static struct k_mutex sub_lock;
static struct k_work_delayable sub_work;
static bool sub_started = false;

static struct deos_sub_thread_ctx active_threads[DEOS_SUB_MAX_ACTIVE_THREADS];
static struct k_spinlock active_threads_lock;

static uint32_t fnv1a_32(const uint8_t *data, uint8_t len)
{
    uint32_t hash = 2166136261UL;
    for (uint8_t i = 0U; i < len; i++) {
        hash ^= (uint32_t)data[i];
        hash *= 16777619UL;
    }
    return hash;
}

static void sub_ctx_enter(void)
{
    if (k_is_in_isr()) {
        return;
    }
    k_tid_t tid = k_current_get();
    if (!tid) {
        return;
    }

    k_spinlock_key_t key = k_spin_lock(&active_threads_lock);
    int free_slot = -1;
    for (int i = 0; i < DEOS_SUB_MAX_ACTIVE_THREADS; i++) {
        if (active_threads[i].in_use && active_threads[i].tid == tid) {
            active_threads[i].depth++;
            k_spin_unlock(&active_threads_lock, key);
            return;
        }
        if (!active_threads[i].in_use && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        active_threads[free_slot].in_use = true;
        active_threads[free_slot].tid = tid;
        active_threads[free_slot].depth = 1U;
    }
    k_spin_unlock(&active_threads_lock, key);
}

static void sub_ctx_leave(void)
{
    if (k_is_in_isr()) {
        return;
    }
    k_tid_t tid = k_current_get();
    if (!tid) {
        return;
    }

    k_spinlock_key_t key = k_spin_lock(&active_threads_lock);
    for (int i = 0; i < DEOS_SUB_MAX_ACTIVE_THREADS; i++) {
        if (active_threads[i].in_use && active_threads[i].tid == tid) {
            if (active_threads[i].depth > 1U) {
                active_threads[i].depth--;
            } else {
                active_threads[i].in_use = false;
                active_threads[i].tid = NULL;
                active_threads[i].depth = 0U;
            }
            break;
        }
    }
    k_spin_unlock(&active_threads_lock, key);
}

bool deos_subscription_is_active_on_current_thread(void)
{
    if (k_is_in_isr()) {
        return false;
    }
    k_tid_t tid = k_current_get();
    if (!tid) {
        return false;
    }

    bool active = false;
    k_spinlock_key_t key = k_spin_lock(&active_threads_lock);
    for (int i = 0; i < DEOS_SUB_MAX_ACTIVE_THREADS; i++) {
        if (active_threads[i].in_use && active_threads[i].tid == tid) {
            active = true;
            break;
        }
    }
    k_spin_unlock(&active_threads_lock, key);
    return active;
}

static bool is_builtin_subscribable(deos_service_id_t service, uint8_t command)
{
    return (service == DEOS_SERVICE_SYSTEM &&
            (command == DEOS_CMD_SYSTEM_HEARTBEAT ||
             command == DEOS_CMD_SYSTEM_STATE));
}

static void sub_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    deos_subscription_process();
    if (sub_started) {
        k_work_reschedule(&sub_work, K_MSEC(10));
    }
}

int deos_subscription_init(void)
{
    k_mutex_init(&sub_lock);
    memset(sub_table, 0, sizeof(sub_table));
    k_spinlock_key_t key = k_spin_lock(&active_threads_lock);
    memset(active_threads, 0, sizeof(active_threads));
    k_spin_unlock(&active_threads_lock, key);
    k_work_init_delayable(&sub_work, sub_work_handler);
    LOG_DBG("Subscription engine initialized (Max slots: %d)", DEOS_MAX_SUBSCRIPTIONS);
    return 0;
}

int deos_subscription_start(void)
{
    sub_started = true;
    k_work_reschedule(&sub_work, K_MSEC(10));
    LOG_DBG("Subscription engine scheduler started");
    return 0;
}

static void send_subscribe_response(const deos_message_t *msg,
                                    deos_result_t result,
                                    uint8_t target_service,
                                    uint8_t target_command,
                                    uint16_t actual_interval_ms)
{
    /*
     * deos_send_response() already prepends payload[0] = (uint8_t)result.
     * Pass only the 4-byte body following result_code so the wire payload is
     * exactly 5 bytes matching struct deos_subscribe_resp_payload (ICD v2.0).
     */
    struct deos_subscribe_resp_payload resp = {0};
    resp.result_code = (uint8_t)result;
    resp.target_service = target_service;
    resp.target_command = target_command;
    deos_put_u16_le((uint8_t *)&resp.actual_interval_ms, actual_interval_ms);

    deos_send_response(msg, result, &resp.target_service,
                       sizeof(resp) - sizeof(resp.result_code));
}

static void update_slot_hash(int slot_idx,
                             const struct deos_subscription_entry *expected,
                             uint32_t new_hash,
                             int64_t now_ms)
{
    if (slot_idx < 0 || slot_idx >= DEOS_MAX_SUBSCRIPTIONS) {
        return;
    }

    k_mutex_lock(&sub_lock, K_FOREVER);
    if (sub_table[slot_idx].in_use &&
        sub_table[slot_idx].local_node == expected->local_node &&
        sub_table[slot_idx].subscriber_node == expected->subscriber_node &&
        sub_table[slot_idx].service == expected->service &&
        sub_table[slot_idx].command == expected->command) {
        sub_table[slot_idx].last_hash = new_hash;
        sub_table[slot_idx].has_last_hash = true;
        sub_table[slot_idx].last_sent_ms = now_ms;
    }
    k_mutex_unlock(&sub_lock);
}

/*
 * Delivers one telemetry snapshot for a subscription slot.
 * If only_if_changed is true (automatic ON_CHANGE poll), computes FNV-1a 32-bit
 * hash on TELEMETRY / built-in providers and suppresses transmission when unchanged.
 */
static int deliver_subscription_entry(const struct deos_subscription_entry *entry,
                                      bool only_if_changed,
                                      uint32_t *out_hash,
                                      bool *out_hash_valid,
                                      bool *out_sent)
{
    *out_hash = 0U;
    *out_hash_valid = false;
    *out_sent = false;

    deos_message_t synth_msg;
    memset(&synth_msg, 0, sizeof(synth_msg));
    synth_msg.destination   = entry->local_node;
    synth_msg.source        = entry->subscriber_node;
    synth_msg.priority      = DEOS_PRIO_STATUS;
    synth_msg.message_class = DEOS_CLASS_REQUEST;
    synth_msg.service       = entry->service;
    synth_msg.command       = entry->command;
    synth_msg.version       = DEOS_PROTOCOL_VERSION;
    synth_msg.payload_len   = 0;

    const deos_registry_entry_t *reg_entry = deos_dispatch_find_entry(
        entry->local_node, DEOS_CLASS_REQUEST, entry->service, entry->command);

    if (reg_entry != NULL) {
        if (reg_entry->kind == DEOS_HANDLER_TELEMETRY && reg_entry->fn.telemetry != NULL) {
            uint8_t buf[DEOS_MAX_PAYLOAD_LEN - 1];
            uint8_t len = 0;
            deos_result_t res = reg_entry->fn.telemetry(&synth_msg, buf, &len, reg_entry->user_data);
            if (res != DEOS_RESULT_SUCCESS || len > (DEOS_MAX_PAYLOAD_LEN - 1)) {
                if (!only_if_changed) {
                    LOG_DBG("Subscription telemetry provider returned 0x%02X for Svc: 0x%02X Cmd: 0x%02X",
                            res, entry->service, entry->command);
                    deos_fault_raise_for_node(entry->local_node,
                                              DEOS_FAULT_SUB_DISPATCH_FAILED,
                                              DEOS_FAULT_SEVERITY_WARNING);
                }
                return -EIO;
            }

            uint32_t h = fnv1a_32(buf, len);
            *out_hash = h;
            *out_hash_valid = true;

            if (only_if_changed && entry->has_last_hash && h == entry->last_hash) {
                return 0;
            }

            int send_rc = deos_send_from_node(
                entry->local_node,
                entry->subscriber_node,
                DEOS_PRIO_STATUS,
                DEOS_CLASS_STATUS,
                entry->service,
                entry->command,
                (len > 0) ? buf : NULL,
                len);
            if (send_rc == 0) {
                *out_sent = true;
            }
            return send_rc;
        }

        if (reg_entry->kind == DEOS_HANDLER_RAW && reg_entry->fn.raw != NULL) {
            if (only_if_changed) {
                /* Raw handlers use explicit deos_subscription_notify_change() for ON_CHANGE */
                return 0;
            }
            sub_ctx_enter();
            int ret = reg_entry->fn.raw(&synth_msg, reg_entry->user_data);
            sub_ctx_leave();
            if (ret != 0) {
                LOG_DBG("Subscription raw handler returned %d for Svc: 0x%02X Cmd: 0x%02X",
                        ret, entry->service, entry->command);
                deos_fault_raise_for_node(entry->local_node,
                                          DEOS_FAULT_SUB_DISPATCH_FAILED,
                                          DEOS_FAULT_SEVERITY_WARNING);
                return ret;
            }
            *out_sent = true;
            return 0;
        }
    }

    if (is_builtin_subscribable(entry->service, entry->command)) {
        deos_state_t current_state;
        if (deos_get_local_node_state(entry->local_node, &current_state) != 0) {
            current_state = DEOS_STATE_UNKNOWN;
        }
        uint8_t state_byte = (uint8_t)current_state;
        uint32_t h = fnv1a_32(&state_byte, 1U);
        *out_hash = h;
        *out_hash_valid = true;

        if (only_if_changed && entry->has_last_hash && h == entry->last_hash) {
            return 0;
        }

        deos_priority_t prio = (entry->command == DEOS_CMD_SYSTEM_HEARTBEAT)
                                   ? DEOS_PRIO_NETWORK
                                   : DEOS_PRIO_STATUS;
        int send_rc = deos_send_from_node(
            entry->local_node,
            entry->subscriber_node,
            prio,
            DEOS_CLASS_STATUS,
            DEOS_SERVICE_SYSTEM,
            entry->command,
            &state_byte,
            sizeof(state_byte));
        if (send_rc == 0) {
            *out_sent = true;
        }
        return send_rc;
    }

    LOG_WRN("Registered subscription has no matching handler on node 0x%02X (Svc: 0x%02X Cmd: 0x%02X)",
            entry->local_node, entry->service, entry->command);
    deos_fault_raise_for_node(entry->local_node,
                              DEOS_FAULT_SUB_HANDLER_NOT_FOUND,
                              DEOS_FAULT_SEVERITY_ERROR);
    return -ENOENT;
}

void deos_subscription_handle_subscribe(const deos_message_t *msg)
{
    if (!msg) return;

    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST || msg->destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_WRN("Broadcast subscribe from 0x%02X rejected", msg->source);
        deos_fault_raise(DEOS_FAULT_SUB_BROADCAST_REJECTED, DEOS_FAULT_SEVERITY_WARNING);
        return;
    }

    if (msg->payload_len < sizeof(struct deos_subscribe_req_payload)) {
        LOG_ERR("Invalid SUBSCRIBE payload length: %d", msg->payload_len);
        deos_fault_raise_for_node(msg->destination, DEOS_FAULT_SUB_MALFORMED_PAYLOAD, DEOS_FAULT_SEVERITY_WARNING);
        deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
        return;
    }

    const struct deos_subscribe_req_payload *req =
        (const struct deos_subscribe_req_payload *)msg->payload;

    deos_node_id_t local_node = msg->destination;
    deos_node_id_t subscriber = msg->source;
    uint16_t interval_ms = deos_get_u16_le((const uint8_t *)&req->interval_ms);
    uint16_t lease_ttl_s = deos_get_u16_le((const uint8_t *)&req->lease_ttl_s);

    /* interval_ms == 0 means unsubscribe */
    if (interval_ms == 0) {
        k_mutex_lock(&sub_lock, K_FOREVER);
        for (int i = 0; i < DEOS_MAX_SUBSCRIPTIONS; i++) {
            if (sub_table[i].in_use &&
                sub_table[i].local_node == local_node &&
                sub_table[i].subscriber_node == subscriber &&
                sub_table[i].service == req->target_service &&
                sub_table[i].command == req->target_command) {
                sub_table[i].in_use = false;
                LOG_INF("Unsubscribed 0x%02X from Svc: 0x%02X, Cmd: 0x%02X",
                        subscriber, req->target_service, req->target_command);
            }
        }
        k_mutex_unlock(&sub_lock);
        send_subscribe_response(msg, DEOS_RESULT_SUCCESS,
                                req->target_service, req->target_command, 0);
        return;
    }

    /* Check if local node has a TELEMETRY/RAW REQUEST handler or built-in provider */
    const deos_registry_entry_t *entry = deos_dispatch_find_entry(
        local_node, DEOS_CLASS_REQUEST,
        (deos_service_id_t)req->target_service, req->target_command);

    if (!entry && !is_builtin_subscribable((deos_service_id_t)req->target_service, req->target_command)) {
        LOG_WRN("Subscription rejected: Node 0x%02X has no handler for Svc: 0x%02X, Cmd: 0x%02X",
                local_node, req->target_service, req->target_command);
        deos_fault_raise_for_node(local_node, DEOS_FAULT_SUB_HANDLER_NOT_FOUND, DEOS_FAULT_SEVERITY_WARNING);
        send_subscribe_response(msg, DEOS_RESULT_UNSUPPORTED,
                                req->target_service, req->target_command, 0);
        return;
    }

    /* Enforce minimum resolution of 10 ms for periodic streams; preserve ON_CHANGE */
    uint16_t actual_interval = (interval_ms == DEOS_INTERVAL_ON_CHANGE) ?
                                DEOS_INTERVAL_ON_CHANGE : ((interval_ms < 10) ? 10 : interval_ms);

    k_mutex_lock(&sub_lock, K_FOREVER);

    int existing_slot = -1;
    int free_slot = -1;

    for (int i = 0; i < DEOS_MAX_SUBSCRIPTIONS; i++) {
        if (sub_table[i].in_use) {
            if (sub_table[i].local_node == local_node &&
                sub_table[i].subscriber_node == subscriber &&
                sub_table[i].service == req->target_service &&
                sub_table[i].command == req->target_command) {
                existing_slot = i;
                break;
            }
        } else if (free_slot == -1) {
            free_slot = i;
        }
    }

    int target_slot = (existing_slot != -1) ? existing_slot : free_slot;

    if (target_slot == -1) {
        k_mutex_unlock(&sub_lock);
        LOG_WRN("Subscription table full on node 0x%02X", local_node);
        deos_fault_raise_for_node(local_node, DEOS_FAULT_SUB_TABLE_FULL, DEOS_FAULT_SEVERITY_WARNING);
        send_subscribe_response(msg, DEOS_RESULT_BUSY,
                                req->target_service, req->target_command, 0);
        return;
    }

    int64_t now = k_uptime_get();
    sub_table[target_slot].in_use          = true;
    sub_table[target_slot].local_node      = local_node;
    sub_table[target_slot].subscriber_node = subscriber;
    sub_table[target_slot].service         = (deos_service_id_t)req->target_service;
    sub_table[target_slot].command         = req->target_command;
    sub_table[target_slot].interval_ms     = actual_interval;
    sub_table[target_slot].last_sent_ms    = (actual_interval == DEOS_INTERVAL_ON_CHANGE)
                                                 ? (now - DEOS_SUB_ON_CHANGE_POLL_MS)
                                                 : now;
    sub_table[target_slot].expire_time_ms  = (lease_ttl_s > 0) ? (now + (int64_t)lease_ttl_s * 1000) : 0;
    sub_table[target_slot].last_hash       = 0U;
    sub_table[target_slot].has_last_hash   = false;

    k_mutex_unlock(&sub_lock);

    LOG_INF("Node 0x%02X subscribed 0x%02X to Svc: 0x%02X Cmd: 0x%02X @ %u ms (TTL: %u s)",
            local_node, subscriber, req->target_service, req->target_command, actual_interval, lease_ttl_s);

    send_subscribe_response(msg, DEOS_RESULT_SUCCESS,
                            req->target_service, req->target_command, actual_interval);
}

void deos_subscription_handle_unsubscribe(const deos_message_t *msg)
{
    if (!msg) return;

    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST || msg->destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_WRN("Broadcast unsubscribe from 0x%02X rejected", msg->source);
        deos_fault_raise(DEOS_FAULT_SUB_BROADCAST_REJECTED, DEOS_FAULT_SEVERITY_WARNING);
        return;
    }

    if (msg->payload_len < sizeof(struct deos_unsubscribe_req_payload)) {
        LOG_ERR("Invalid UNSUBSCRIBE payload length: %d", msg->payload_len);
        deos_fault_raise_for_node(msg->destination, DEOS_FAULT_SUB_MALFORMED_PAYLOAD, DEOS_FAULT_SEVERITY_WARNING);
        deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
        return;
    }

    const struct deos_unsubscribe_req_payload *req =
        (const struct deos_unsubscribe_req_payload *)msg->payload;

    deos_node_id_t local_node = msg->destination;
    deos_node_id_t subscriber = msg->source;

    k_mutex_lock(&sub_lock, K_FOREVER);
    int removed_count = 0;

    for (int i = 0; i < DEOS_MAX_SUBSCRIPTIONS; i++) {
        if (sub_table[i].in_use &&
            sub_table[i].local_node == local_node &&
            sub_table[i].subscriber_node == subscriber) {

            bool match = false;
            if (req->target_service == 0xFF) {
                match = true; /* All services */
            } else if (sub_table[i].service == req->target_service) {
                if (req->target_command == 0xFF || sub_table[i].command == req->target_command) {
                    match = true;
                }
            }

            if (match) {
                sub_table[i].in_use = false;
                removed_count++;
            }
        }
    }
    k_mutex_unlock(&sub_lock);

    LOG_INF("Node 0x%02X removed %d subscriptions for subscriber 0x%02X",
            local_node, removed_count, subscriber);

    deos_send_response(msg, DEOS_RESULT_SUCCESS, NULL, 0);
}

void deos_subscription_process(void)
{
    int64_t now = k_uptime_get();

    for (int i = 0; i < DEOS_MAX_SUBSCRIPTIONS; i++) {
        struct deos_subscription_entry entry = {0};
        bool should_trigger = false;
        bool is_on_change_poll = false;

        k_mutex_lock(&sub_lock, K_FOREVER);
        if (sub_table[i].in_use) {
            /* Check TTL expiration */
            if (sub_table[i].expire_time_ms > 0 && now >= sub_table[i].expire_time_ms) {
                LOG_INF("Subscription expired: 0x%02X -> 0x%02X (Svc: 0x%02X Cmd: 0x%02X)",
                        sub_table[i].subscriber_node, sub_table[i].local_node,
                        sub_table[i].service, sub_table[i].command);
                sub_table[i].in_use = false;
            } else if (sub_table[i].interval_ms == DEOS_INTERVAL_ON_CHANGE) {
                if (now - sub_table[i].last_sent_ms >= DEOS_SUB_ON_CHANGE_POLL_MS) {
                    sub_table[i].last_sent_ms = now;
                    entry = sub_table[i];
                    should_trigger = true;
                    is_on_change_poll = true;
                }
            } else if (now - sub_table[i].last_sent_ms >= sub_table[i].interval_ms) {
                sub_table[i].last_sent_ms = now;
                entry = sub_table[i];
                should_trigger = true;
            }
        }
        k_mutex_unlock(&sub_lock);

        if (should_trigger) {
            uint32_t new_hash = 0U;
            bool hash_valid = false;
            bool sent = false;
            (void)deliver_subscription_entry(&entry, is_on_change_poll,
                                             &new_hash, &hash_valid, &sent);
            if (is_on_change_poll && hash_valid && sent) {
                update_slot_hash(i, &entry, new_hash, now);
            }
        }
    }
}

int deos_subscribe_from_node(deos_node_id_t source_node, deos_node_id_t destination,
                             deos_service_id_t service, uint8_t command,
                             uint16_t interval_ms, uint16_t lease_ttl_s)
{
    if (!deos_is_local_node(source_node)) {
        LOG_ERR("Cannot subscribe from non-local node 0x%02X", source_node);
        return -EPERM;
    }

    if (destination == DEOS_NODE_GLOBAL_BROADCAST || destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_ERR("Broadcast subscribe rejected");
        deos_fault_raise_for_node(source_node, DEOS_FAULT_SUB_BROADCAST_REJECTED, DEOS_FAULT_SEVERITY_WARNING);
        return -EINVAL;
    }

    struct deos_subscribe_req_payload req;
    req.target_service = (uint8_t)service;
    req.target_command = command;
    deos_put_u16_le((uint8_t *)&req.interval_ms, interval_ms);
    deos_put_u16_le((uint8_t *)&req.lease_ttl_s, lease_ttl_s);

    return deos_send_from_node(
        source_node,
        destination,
        DEOS_PRIO_SERVICE,
        DEOS_CLASS_REQUEST,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_SUBSCRIBE,
        &req,
        sizeof(req));
}

int deos_subscribe(deos_node_id_t destination, deos_service_id_t service,
                   uint8_t command, uint16_t interval_ms, uint16_t lease_ttl_s)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_subscribe_from_node(
        config->node_id, destination, service, command, interval_ms, lease_ttl_s);
}

int deos_unsubscribe_from_node(deos_node_id_t source_node, deos_node_id_t destination,
                               deos_service_id_t service, uint8_t command)
{
    if (!deos_is_local_node(source_node)) {
        LOG_ERR("Cannot unsubscribe from non-local node 0x%02X", source_node);
        return -EPERM;
    }

    if (destination == DEOS_NODE_GLOBAL_BROADCAST || destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_ERR("Broadcast unsubscribe rejected");
        deos_fault_raise_for_node(source_node, DEOS_FAULT_SUB_BROADCAST_REJECTED, DEOS_FAULT_SEVERITY_WARNING);
        return -EINVAL;
    }

    struct deos_unsubscribe_req_payload req;
    req.target_service = (uint8_t)service;
    req.target_command = command;

    return deos_send_from_node(
        source_node,
        destination,
        DEOS_PRIO_SERVICE,
        DEOS_CLASS_REQUEST,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_UNSUBSCRIBE,
        &req,
        sizeof(req));
}

int deos_unsubscribe(deos_node_id_t destination, deos_service_id_t service, uint8_t command)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_unsubscribe_from_node(
        config->node_id, destination, service, command);
}

int deos_subscription_notify_change_for_node(deos_node_id_t local_node,
                                             deos_service_id_t service,
                                             uint8_t command)
{
    if (!deos_is_local_node(local_node)) {
        return -EPERM;
    }

    struct deos_subscription_entry targets[DEOS_MAX_SUBSCRIPTIONS];
    int target_slots[DEOS_MAX_SUBSCRIPTIONS];
    int target_count = 0;
    int64_t now = k_uptime_get();

    k_mutex_lock(&sub_lock, K_FOREVER);
    for (int i = 0; i < DEOS_MAX_SUBSCRIPTIONS; i++) {
        if (sub_table[i].in_use &&
            sub_table[i].local_node == local_node &&
            sub_table[i].service == service &&
            sub_table[i].command == command &&
            sub_table[i].interval_ms == DEOS_INTERVAL_ON_CHANGE) {

            /* Check TTL expiry */
            if (sub_table[i].expire_time_ms > 0 && now >= sub_table[i].expire_time_ms) {
                LOG_INF("Subscription expired: 0x%02X -> 0x%02X (Svc: 0x%02X Cmd: 0x%02X)",
                        sub_table[i].subscriber_node, sub_table[i].local_node,
                        sub_table[i].service, sub_table[i].command);
                sub_table[i].in_use = false;
                continue;
            }

            sub_table[i].last_sent_ms = now;
            targets[target_count] = sub_table[i];
            target_slots[target_count] = i;
            target_count++;
        }
    }
    k_mutex_unlock(&sub_lock);

    int notified = 0;
    for (int i = 0; i < target_count; i++) {
        uint32_t new_hash = 0U;
        bool hash_valid = false;
        bool sent = false;
        int rc = deliver_subscription_entry(&targets[i], false,
                                            &new_hash, &hash_valid, &sent);
        if (rc == 0 && sent) {
            if (hash_valid) {
                update_slot_hash(target_slots[i], &targets[i], new_hash, now);
            }
            notified++;
        }
    }

    return notified;
}

int deos_subscription_notify_change(deos_service_id_t service, uint8_t command)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_subscription_notify_change_for_node(config->node_id, service, command);
}
