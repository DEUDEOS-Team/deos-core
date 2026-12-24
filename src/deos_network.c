#include <deos/deos.h>
#include "deos_internal.h"
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_network, LOG_LEVEL_INF);

int deos_send_ping(
    deos_node_id_t destination,
    uint32_t ping_id)
{
    if (destination == DEOS_NODE_GLOBAL_BROADCAST || destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_ERR("Broadcast PING rejected");
        return -EINVAL; /* Do not allow broadcast ping to avoid response storm */
    }

    uint8_t payload[4];
    deos_put_u32_le(payload, ping_id);

    return deos_send(
        destination,
        DEOS_PRIO_NETWORK,
        DEOS_CLASS_REQUEST,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_PING,
        payload,
        sizeof(payload));
}

int deos_send_heartbeat_from_node(deos_node_id_t source_node, deos_state_t current_state)
{
    if (!deos_is_local_node(source_node)) {
        LOG_ERR("Cannot send heartbeat from unregistered node 0x%02X", source_node);
        return -EPERM;
    }

    struct deos_heartbeat_payload payload;
    payload.current_state = current_state;

    return deos_send_from_node(
        source_node,
        DEOS_NODE_CAN_BROADCAST,
        DEOS_PRIO_NETWORK,
        DEOS_CLASS_STATUS,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_HEARTBEAT,
        &payload,
        sizeof(payload));
}

int deos_send_heartbeat(deos_state_t current_state)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_send_heartbeat_from_node(config->node_id, current_state);
}

void deos_handle_ping(const deos_message_t *msg)
{
    if (!msg) {
        return;
    }

    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST || msg->destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_WRN("Broadcast PING from 0x%02X ignored", msg->source);
        return;
    }

    if (msg->payload_len != 4) {
        LOG_WRN("Invalid PING payload length: %d", msg->payload_len);
        deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
        return;
    }

    uint32_t ping_id = deos_get_u32_le(msg->payload);
    LOG_DBG("Received PING from 0x%02X with ID 0x%08X", msg->source, ping_id);

    /* Pattern A v2.0: reply with DEOS_CLASS_RESPONSE on DEOS_CMD_SYSTEM_PING [result, ping_id] */
    int ret = deos_send_response(msg, DEOS_RESULT_SUCCESS, msg->payload, msg->payload_len);
    if (ret != 0) {
        LOG_ERR("Failed to send PING response to 0x%02X: %d", msg->source, ret);
    }
}

/*
 * Node Info (GET_NODE_INFO) Storage and Handlers
 */
struct deos_local_node_info {
    bool configured;
    uint8_t hw_type;
    uint8_t fw_version_major;
    uint8_t fw_version_minor;
    uint8_t fw_version_patch;
    uint32_t git_hash;
    uint32_t supported_services;
};

static struct deos_local_node_info local_node_info_tbl[DEOS_MAX_LOCAL_NODES];

int deos_network_get_node_info(deos_node_id_t node_id, struct deos_node_info_payload *out)
{
    if (!out) {
        return -EINVAL;
    }

    int idx = deos_get_local_node_index(node_id);
    if (idx < 0) {
        return -ENOENT;
    }

    memset(out, 0, sizeof(*out));
    out->node_id       = (uint8_t)node_id;
    out->proto_version = DEOS_PROTOCOL_VERSION;
    if (local_node_info_tbl[idx].configured) {
        out->hw_type            = local_node_info_tbl[idx].hw_type;
        out->fw_version_major   = local_node_info_tbl[idx].fw_version_major;
        out->fw_version_minor   = local_node_info_tbl[idx].fw_version_minor;
        out->fw_version_patch   = local_node_info_tbl[idx].fw_version_patch;
        out->git_hash           = local_node_info_tbl[idx].git_hash;
        out->supported_services = local_node_info_tbl[idx].supported_services;
    }
    return 0;
}

int deos_set_node_info_for_node(deos_node_id_t node_id, uint8_t hw_type,
                                uint8_t fw_maj, uint8_t fw_min, uint8_t fw_patch,
                                uint32_t git_hash, uint32_t supported_services)
{
    int idx = deos_get_local_node_index(node_id);
    if (idx < 0) {
        LOG_ERR("Cannot configure node info for unregistered node 0x%02X", node_id);
        return -EPERM;
    }

    local_node_info_tbl[idx].configured         = true;
    local_node_info_tbl[idx].hw_type            = hw_type;
    local_node_info_tbl[idx].fw_version_major   = fw_maj;
    local_node_info_tbl[idx].fw_version_minor   = fw_min;
    local_node_info_tbl[idx].fw_version_patch   = fw_patch;
    local_node_info_tbl[idx].git_hash           = git_hash;
    local_node_info_tbl[idx].supported_services = supported_services;

    LOG_INF("Node info configured for 0x%02X (HW: 0x%02X, FW: %u.%u.%u)",
            node_id, hw_type, fw_maj, fw_min, fw_patch);
    return 0;
}

int deos_set_node_info(uint8_t hw_type, uint8_t fw_maj, uint8_t fw_min, uint8_t fw_patch,
                       uint32_t git_hash, uint32_t supported_services)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_set_node_info_for_node(config->node_id, hw_type, fw_maj, fw_min, fw_patch,
                                       git_hash, supported_services);
}

int deos_send_node_info_request_from_node(deos_node_id_t source_node, deos_node_id_t destination)
{
    if (destination == DEOS_NODE_GLOBAL_BROADCAST || destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_ERR("Broadcast GET_NODE_INFO request rejected");
        return -EINVAL;
    }

    if (!deos_is_local_node(source_node)) {
        LOG_ERR("Cannot send GET_NODE_INFO request from unregistered node 0x%02X", source_node);
        return -EPERM;
    }

    return deos_send_from_node(
        source_node,
        destination,
        DEOS_PRIO_NETWORK,
        DEOS_CLASS_REQUEST,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_NODE_INFO,
        NULL,
        0);
}

int deos_send_node_info_request(deos_node_id_t destination)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_send_node_info_request_from_node(config->node_id, destination);
}

void deos_handle_node_info(const deos_message_t *msg)
{
    if (!msg) {
        return;
    }

    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST || msg->destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_WRN("Broadcast NODE_INFO from 0x%02X ignored", msg->source);
        return;
    }

    int idx = deos_get_local_node_index(msg->destination);
    if (idx < 0) {
        LOG_WRN("NODE_INFO for non-local node 0x%02X", msg->destination);
        return;
    }

    struct deos_node_info_payload resp;
    memset(&resp, 0, sizeof(resp));

    resp.result_code   = (uint8_t)DEOS_RESULT_SUCCESS;
    resp.node_id       = (uint8_t)msg->destination;
    resp.proto_version = DEOS_PROTOCOL_VERSION; /* 0x20 = v2.0 */
    resp.reserved      = 0x00;

    if (local_node_info_tbl[idx].configured) {
        resp.hw_type            = local_node_info_tbl[idx].hw_type;
        resp.fw_version_major   = local_node_info_tbl[idx].fw_version_major;
        resp.fw_version_minor   = local_node_info_tbl[idx].fw_version_minor;
        resp.fw_version_patch   = local_node_info_tbl[idx].fw_version_patch;
        resp.git_hash           = local_node_info_tbl[idx].git_hash;
        resp.supported_services = local_node_info_tbl[idx].supported_services;
    } else {
        /* Defaults if not explicitly configured by app */
#if defined(CONFIG_SOC_SERIES_STM32H5X)
        resp.hw_type = DEOS_HW_TYPE_STM32H5;
#elif defined(CONFIG_SOC_SERIES_STM32F4X)
        resp.hw_type = DEOS_HW_TYPE_STM32F4;
#else
        resp.hw_type = DEOS_HW_TYPE_UNKNOWN;
#endif
        resp.fw_version_major   = 1;
        resp.fw_version_minor   = 0;
        resp.fw_version_patch   = 0;
        resp.git_hash           = 0;
        resp.supported_services = (1U << DEOS_SERVICE_SYSTEM);
    }

    uint32_t uptime_s = (uint32_t)(k_uptime_get() / 1000);
    resp.uptime_s = uptime_s;

    LOG_DBG("Sending NODE_INFO response to 0x%02X from 0x%02X (Uptime: %u s)",
            msg->source, msg->destination, uptime_s);

    int ret = deos_send_from_node(
        msg->destination,
        msg->source,
        DEOS_PRIO_NETWORK,
        DEOS_CLASS_RESPONSE,
        DEOS_SERVICE_SYSTEM,
        DEOS_CMD_SYSTEM_NODE_INFO,
        &resp,
        sizeof(resp));

    if (ret != 0) {
        LOG_ERR("Failed to send NODE_INFO response to 0x%02X: %d", msg->source, ret);
    }
}

/*
 * Per-Transport Runtime Network Statistics (GET_NET_STATS)
 */
struct deos_transport_stats_atomic {
    atomic_t rx_frames;
    atomic_t tx_frames;
    atomic_t rx_bytes;
    atomic_t tx_bytes;
    atomic_t dropped_no_route;
    atomic_t dropped_queue_full;
    atomic_t crc_errors;
};

struct deos_net_stats_transfer {
    bool active;
    deos_node_id_t source_node;
    deos_node_id_t destination;
    uint8_t next_transport;
    struct k_mutex lock;
    struct k_work_delayable work;
};

static struct deos_transport_stats_atomic net_stats_tbl[DEOS_TRANSPORT_COUNT];
static struct deos_net_stats_transfer net_stats_xfer;

static void pack_net_stats_body(deos_transport_t transport_id,
                                const struct deos_transport_stats *st,
                                uint8_t out[29])
{
    out[0] = (uint8_t)transport_id;
    deos_put_u32_le(&out[1],  st->rx_frames);
    deos_put_u32_le(&out[5],  st->tx_frames);
    deos_put_u32_le(&out[9],  st->rx_bytes);
    deos_put_u32_le(&out[13], st->tx_bytes);
    deos_put_u32_le(&out[17], st->dropped_no_route);
    deos_put_u32_le(&out[21], st->dropped_queue_full);
    deos_put_u32_le(&out[25], st->crc_errors);
}

static void send_net_stats_frame(deos_node_id_t source_node,
                                 deos_node_id_t destination,
                                 deos_transport_t transport_id,
                                 const struct deos_transport_stats *st)
{
    uint8_t payload[30];
    payload[0] = (uint8_t)DEOS_RESULT_SUCCESS;
    pack_net_stats_body(transport_id, st, &payload[1]);

    int ret = deos_send_from_node(
        source_node,
        destination,
        DEOS_PRIO_STATUS,
        DEOS_CLASS_RESPONSE,
        DEOS_SERVICE_DIAGNOSTIC,
        DEOS_CMD_DIAG_NET_STATS,
        payload,
        sizeof(payload));
    if (ret != 0) {
        LOG_WRN("Failed to send NET_STATS response (trp=0x%02X) to 0x%02X: %d",
                transport_id, destination, ret);
    }
}

static bool is_transport_supported(deos_transport_t transport)
{
    if (transport == DEOS_TRANSPORT_LOCAL) {
        return true;
    }
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return false;
    }
    return (deos_router_get_transport(transport) != NULL);
}

static void net_stats_transfer_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    deos_node_id_t src = DEOS_NODE_INVALID;
    deos_node_id_t dst = DEOS_NODE_INVALID;
    uint8_t trp_idx = DEOS_TRANSPORT_COUNT;

    k_mutex_lock(&net_stats_xfer.lock, K_FOREVER);
    if (!net_stats_xfer.active) {
        k_mutex_unlock(&net_stats_xfer.lock);
        return;
    }
    src = net_stats_xfer.source_node;
    dst = net_stats_xfer.destination;
    trp_idx = net_stats_xfer.next_transport;
    while (trp_idx < DEOS_TRANSPORT_COUNT &&
           !is_transport_supported((deos_transport_t)trp_idx)) {
        trp_idx++;
    }
    if (trp_idx < DEOS_TRANSPORT_COUNT) {
        net_stats_xfer.next_transport = (uint8_t)(trp_idx + 1U);
    } else {
        net_stats_xfer.next_transport = DEOS_TRANSPORT_COUNT;
        net_stats_xfer.active = false;
    }
    k_mutex_unlock(&net_stats_xfer.lock);

    if (trp_idx < DEOS_TRANSPORT_COUNT) {
        struct deos_transport_stats snap = {0};
        (void)deos_net_stats_get((deos_transport_t)trp_idx, &snap);
        send_net_stats_frame(src, dst, (deos_transport_t)trp_idx, &snap);
        k_work_schedule(&net_stats_xfer.work, K_MSEC(20));
    } else {
        struct deos_transport_stats empty = {0};
        send_net_stats_frame(src, dst, DEOS_TRANSPORT_UNKNOWN, &empty);
    }
}

int deos_net_stats_init(void)
{
    deos_net_stats_reset_all();
    k_mutex_init(&net_stats_xfer.lock);
    net_stats_xfer.active = false;
    net_stats_xfer.source_node = DEOS_NODE_INVALID;
    net_stats_xfer.destination = DEOS_NODE_INVALID;
    net_stats_xfer.next_transport = DEOS_TRANSPORT_CAN_FD;
    k_work_init_delayable(&net_stats_xfer.work, net_stats_transfer_work_handler);
    LOG_DBG("Network statistics engine initialized (%d transports)", DEOS_TRANSPORT_COUNT);
    return 0;
}

void deos_net_stats_record_rx(deos_transport_t transport, uint32_t bytes)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_inc(&net_stats_tbl[transport].rx_frames);
    if (bytes > 0U) {
        atomic_add(&net_stats_tbl[transport].rx_bytes, (atomic_val_t)bytes);
    }
}

void deos_net_stats_record_tx(deos_transport_t transport, uint32_t bytes)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_inc(&net_stats_tbl[transport].tx_frames);
    if (bytes > 0U) {
        atomic_add(&net_stats_tbl[transport].tx_bytes, (atomic_val_t)bytes);
    }
}

void deos_net_stats_record_drop_no_route(deos_transport_t transport)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_inc(&net_stats_tbl[transport].dropped_no_route);
}

void deos_net_stats_record_drop_queue_full(deos_transport_t transport)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_inc(&net_stats_tbl[transport].dropped_queue_full);
}

void deos_net_stats_record_crc_error(deos_transport_t transport)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_inc(&net_stats_tbl[transport].crc_errors);
}

int deos_net_stats_get(deos_transport_t transport, struct deos_transport_stats *out)
{
    if (transport >= DEOS_TRANSPORT_COUNT || !out) {
        return -EINVAL;
    }

    out->rx_frames          = (uint32_t)atomic_get(&net_stats_tbl[transport].rx_frames);
    out->tx_frames          = (uint32_t)atomic_get(&net_stats_tbl[transport].tx_frames);
    out->rx_bytes           = (uint32_t)atomic_get(&net_stats_tbl[transport].rx_bytes);
    out->tx_bytes           = (uint32_t)atomic_get(&net_stats_tbl[transport].tx_bytes);
    out->dropped_no_route   = (uint32_t)atomic_get(&net_stats_tbl[transport].dropped_no_route);
    out->dropped_queue_full = (uint32_t)atomic_get(&net_stats_tbl[transport].dropped_queue_full);
    out->crc_errors         = (uint32_t)atomic_get(&net_stats_tbl[transport].crc_errors);
    return 0;
}

void deos_net_stats_reset(deos_transport_t transport)
{
    if (transport >= DEOS_TRANSPORT_COUNT) {
        return;
    }
    atomic_set(&net_stats_tbl[transport].rx_frames, 0);
    atomic_set(&net_stats_tbl[transport].tx_frames, 0);
    atomic_set(&net_stats_tbl[transport].rx_bytes, 0);
    atomic_set(&net_stats_tbl[transport].tx_bytes, 0);
    atomic_set(&net_stats_tbl[transport].dropped_no_route, 0);
    atomic_set(&net_stats_tbl[transport].dropped_queue_full, 0);
    atomic_set(&net_stats_tbl[transport].crc_errors, 0);
}

void deos_net_stats_reset_all(void)
{
    for (int i = 0; i < DEOS_TRANSPORT_COUNT; i++) {
        deos_net_stats_reset((deos_transport_t)i);
    }
}

void deos_net_stats_handle_get(const deos_message_t *msg)
{
    if (!msg) {
        return;
    }

    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
        msg->destination == DEOS_NODE_CAN_BROADCAST) {
        LOG_WRN("Broadcast GET_NET_STATS from 0x%02X ignored", msg->source);
        return;
    }

    if (!deos_is_local_node(msg->destination)) {
        return;
    }

    if (msg->payload_len > 1U) {
        deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0);
        return;
    }

    /* Single-transport query: 1 byte transport_id (0..DEOS_TRANSPORT_COUNT-1) */
    if (msg->payload_len == 1U && msg->payload[0] != (uint8_t)DEOS_TRANSPORT_UNKNOWN) {
        deos_transport_t trp = (deos_transport_t)msg->payload[0];
        if (trp >= DEOS_TRANSPORT_COUNT) {
            deos_send_response(msg, DEOS_RESULT_OUT_OF_RANGE, NULL, 0);
            return;
        }
        if (!is_transport_supported(trp)) {
            deos_send_response(msg, DEOS_RESULT_UNSUPPORTED, NULL, 0);
            return;
        }
        struct deos_transport_stats snap = {0};
        (void)deos_net_stats_get(trp, &snap);
        uint8_t body[29];
        pack_net_stats_body(trp, &snap, body);
        (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, body, sizeof(body));
        return;
    }

    /* All physical transports query (0 B or 0xFF): non-blocking paced list + 0xFF sentinel */
    k_mutex_lock(&net_stats_xfer.lock, K_FOREVER);
    if (net_stats_xfer.active) {
        k_mutex_unlock(&net_stats_xfer.lock);
        deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0);
        return;
    }
    net_stats_xfer.active = true;
    net_stats_xfer.source_node = msg->destination;
    net_stats_xfer.destination = msg->source;
    net_stats_xfer.next_transport = (uint8_t)DEOS_TRANSPORT_CAN_FD;
    k_work_schedule(&net_stats_xfer.work, K_NO_WAIT);
    k_mutex_unlock(&net_stats_xfer.lock);
}
