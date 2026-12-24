#include <deos/deos_ota.h>
#include <deos/deos_codec.h>
#include <deos/deos_dtc.h>
#include <deos/deos_state.h>
#include "deos_internal.h"

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(deos_ota, LOG_LEVEL_INF);

#if defined(CONFIG_DEOS_OTA)

#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>

#if !DT_NODE_EXISTS(DT_NODELABEL(slot1_partition))
#error "CONFIG_DEOS_OTA requires a 'slot1_partition' devicetree node"
#endif

#define DEOS_OTA_SLOT1_SIZE          ((uint32_t)FIXED_PARTITION_SIZE(slot1_partition))
#define DEOS_OTA_DEFAULT_REBOOT_MS   300U
#define DEOS_OTA_MIN_REBOOT_MS       100U
#define DEOS_OTA_MAX_REBOOT_MS       5000U

enum deos_ota_op_kind {
    DEOS_OTA_OP_NONE = 0,
    DEOS_OTA_OP_BEGIN,
    DEOS_OTA_OP_DATA,
    DEOS_OTA_OP_FINISH,
};

struct deos_ota_pending_op {
    struct k_work work;
    enum deos_ota_op_kind kind;
    deos_message_t req;
    uint32_t offset;
    uint8_t  data[DEOS_OTA_MAX_CHUNK_DATA];
    uint8_t  data_len;
    uint8_t  sha256[32];
};

K_THREAD_STACK_DEFINE(g_ota_wq_stack, CONFIG_DEOS_OTA_WORKQ_STACK_SIZE);
static struct k_work_q g_ota_wq;
static struct k_mutex g_ota_lock;
static struct k_work_delayable g_reboot_work;
static struct deos_ota_pending_op g_pending_op;
static struct flash_img_context g_img_ctx;

static atomic_t g_ota_busy      = ATOMIC_INIT(0);
static atomic_t g_ota_active    = ATOMIC_INIT(0);
static atomic_t g_auto_confirm_done = ATOMIC_INIT(0);

static bool g_ota_inited        = false;
static uint8_t g_ota_state      = DEOS_OTA_STATE_IDLE;
static uint8_t g_ota_last_err   = DEOS_OTA_ERR_NONE;
static uint8_t g_session_src    = DEOS_NODE_INVALID;
static uint8_t g_begin_flags    = 0U;
static uint32_t g_expected_size = 0U;
static uint32_t g_bytes_written = 0U;
static bool g_upgrade_pending   = false;
static int64_t g_standby_since_ms = -1;

static deos_ota_guard_cb_t g_guard_cb = NULL;
static void *g_guard_ctx = NULL;

static bool is_broadcast_dest(deos_node_id_t dst)
{
    return (dst == DEOS_NODE_GLOBAL_BROADCAST || dst == DEOS_NODE_CAN_BROADCAST);
}

static bool is_allowed_ota_source(deos_node_id_t src)
{
    return (src == DEOS_NODE_GROUND_CONTROL ||
            src == DEOS_NODE_DIAG_TOOL ||
            src == DEOS_NODE_ROS_BRIDGE ||
            src == DEOS_NODE_MAIN_STM32);
}

static bool is_disarmed_state(deos_state_t st)
{
    return (st == DEOS_STATE_STANDBY ||
            st == DEOS_STATE_SAFE ||
            st == DEOS_STATE_FAULT);
}

static uint16_t compute_chunk_crc16(uint32_t offset, const uint8_t *data, uint8_t data_len)
{
    uint8_t off_le[4];
    deos_put_u32_le(off_le, offset);
    uint16_t crc = crc16_itu_t(0xFFFFU, off_le, sizeof(off_le));
    if (data && data_len > 0U) {
        crc = crc16_itu_t(crc, data, data_len);
    }
    return crc;
}

static void reboot_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    LOG_WRN("OTA reboot executing (SYS_REBOOT_COLD)...");
    sys_reboot(SYS_REBOOT_COLD);
}

static void send_data_offset_response(const deos_message_t *req, deos_result_t res,
                                      uint32_t next_expected_offset)
{
    uint8_t pl[sizeof(struct deos_ota_data_resp_payload)];
    deos_put_u32_le(pl, next_expected_offset);
    (void)deos_send_response(req, res, pl, (uint8_t)sizeof(pl));
}

static void ota_worker_handler(struct k_work *work)
{
    struct deos_ota_pending_op *op = CONTAINER_OF(work, struct deos_ota_pending_op, work);
    const enum deos_ota_op_kind kind = op->kind;
    const deos_message_t req = op->req;

    switch (kind) {
    case DEOS_OTA_OP_BEGIN: {
        memset(&g_img_ctx, 0, sizeof(g_img_ctx));
        int rc = flash_img_init(&g_img_ctx);
        if (rc != 0) {
            LOG_ERR("flash_img_init failed: %d", rc);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_FLASH_ERROR;
            g_session_src  = DEOS_NODE_INVALID;
            atomic_set(&g_ota_active, 0);
            k_mutex_unlock(&g_ota_lock);

            deos_dtc_raise(DEOS_DTC_OTA_FLASH_WRITE_ERR, DEOS_DTC_SEVERITY_ERROR);
            (void)deos_send_response(&req, DEOS_RESULT_INTERNAL_ERROR, NULL, 0U);
            break;
        }

        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_state     = DEOS_OTA_STATE_RECEIVING;
        g_ota_last_err  = DEOS_OTA_ERR_NONE;
        g_bytes_written = 0U;
        g_upgrade_pending = false;
        k_mutex_unlock(&g_ota_lock);

        uint8_t resp[sizeof(struct deos_ota_begin_resp_payload)];
        deos_put_u16_le(&resp[0], DEOS_OTA_MAX_CHUNK_DATA);
        resp[2] = 1U; /* v1: window_size = 1 (Stop-and-Wait) */
        deos_put_u32_le(&resp[3], 0U);
        deos_put_u32_le(&resp[7], DEOS_OTA_SLOT1_SIZE);
        (void)deos_send_response(&req, DEOS_RESULT_SUCCESS, resp, (uint8_t)sizeof(resp));
        LOG_INF("OTA session started by 0x%02X (expected=%u B, slot1=%u B)",
                req.source, (unsigned)g_expected_size, (unsigned)DEOS_OTA_SLOT1_SIZE);
        break;
    }

    case DEOS_OTA_OP_DATA: {
        int rc = flash_img_buffered_write(&g_img_ctx, op->data, op->data_len, false);
        if (rc != 0) {
            LOG_ERR("flash_img_buffered_write failed at offset %u: %d",
                    (unsigned)op->offset, rc);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_FLASH_ERROR;
            k_mutex_unlock(&g_ota_lock);

            deos_dtc_raise(DEOS_DTC_OTA_FLASH_WRITE_ERR, DEOS_DTC_SEVERITY_ERROR);
            send_data_offset_response(&req, DEOS_RESULT_INTERNAL_ERROR, g_bytes_written);
            break;
        }

        uint32_t next_off = 0U;
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_bytes_written += op->data_len;
        next_off = g_bytes_written;
        k_mutex_unlock(&g_ota_lock);

        send_data_offset_response(&req, DEOS_RESULT_SUCCESS, next_off);
        break;
    }

    case DEOS_OTA_OP_FINISH: {
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        const uint32_t expected = g_expected_size;
        const bool permanent = (g_begin_flags & DEOS_OTA_BEGIN_FLAG_PERMANENT) != 0U;
        g_ota_state = DEOS_OTA_STATE_VERIFYING;
        k_mutex_unlock(&g_ota_lock);

        int rc = flash_img_buffered_write(&g_img_ctx, NULL, 0U, true);
        if (rc != 0) {
            LOG_ERR("Final flash flush failed: %d", rc);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_FLASH_ERROR;
            k_mutex_unlock(&g_ota_lock);
            deos_dtc_raise(DEOS_DTC_OTA_FLASH_WRITE_ERR, DEOS_DTC_SEVERITY_ERROR);
            (void)deos_send_response(&req, DEOS_RESULT_INTERNAL_ERROR, NULL, 0U);
            break;
        }

        const uint8_t slot_id = flash_img_get_upload_slot();
        struct flash_img_check fic = {
            .match = op->sha256,
            .clen  = expected,
        };
        rc = flash_img_check(&g_img_ctx, &fic, slot_id);
        if (rc != 0) {
            LOG_ERR("OTA SHA-256 read-back verification failed: %d", rc);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_HASH_MISMATCH;
            k_mutex_unlock(&g_ota_lock);
            deos_dtc_raise(DEOS_DTC_OTA_INTEGRITY_FAILED, DEOS_DTC_SEVERITY_ERROR);
            (void)deos_send_response(&req, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
            break;
        }

        struct mcuboot_img_header hdr;
        memset(&hdr, 0, sizeof(hdr));
        rc = boot_read_bank_header(slot_id, &hdr, sizeof(hdr));
        if (rc != 0 || hdr.mcuboot_version != 1U) {
            LOG_ERR("OTA slot1 MCUboot header invalid (rc=%d, ver=%u)",
                    rc, (unsigned)hdr.mcuboot_version);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_BAD_HEADER;
            k_mutex_unlock(&g_ota_lock);
            deos_dtc_raise(DEOS_DTC_OTA_INTEGRITY_FAILED, DEOS_DTC_SEVERITY_ERROR);
            (void)deos_send_response(&req, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
            break;
        }

        rc = boot_request_upgrade(permanent ? BOOT_UPGRADE_PERMANENT : BOOT_UPGRADE_TEST);
        if (rc != 0) {
            LOG_ERR("boot_request_upgrade failed: %d", rc);
            k_mutex_lock(&g_ota_lock, K_FOREVER);
            g_ota_state    = DEOS_OTA_STATE_ERROR;
            g_ota_last_err = DEOS_OTA_ERR_FLASH_ERROR;
            k_mutex_unlock(&g_ota_lock);
            deos_dtc_raise(DEOS_DTC_OTA_FLASH_WRITE_ERR, DEOS_DTC_SEVERITY_ERROR);
            (void)deos_send_response(&req, DEOS_RESULT_INTERNAL_ERROR, NULL, 0U);
            break;
        }

        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_state       = DEOS_OTA_STATE_READY_TO_REBOOT;
        g_ota_last_err    = DEOS_OTA_ERR_NONE;
        g_upgrade_pending = true;
        k_mutex_unlock(&g_ota_lock);

        deos_dtc_set_inactive(DEOS_DTC_OTA_CHUNK_CRC_ERR);
        deos_dtc_set_inactive(DEOS_DTC_OTA_BAD_OFFSET);
        deos_dtc_set_inactive(DEOS_DTC_OTA_INTEGRITY_FAILED);
        deos_dtc_set_inactive(DEOS_DTC_OTA_FLASH_WRITE_ERR);

        uint8_t resp[4];
        deos_put_u32_le(resp, expected);
        (void)deos_send_response(&req, DEOS_RESULT_SUCCESS, resp, (uint8_t)sizeof(resp));
        LOG_INF("OTA verified (%u B, SHA-256 + MCUboot hdr OK, mode=%s) -> READY_TO_REBOOT",
                (unsigned)expected, permanent ? "PERMANENT" : "TEST");
        break;
    }

    default:
        break;
    }

    op->kind = DEOS_OTA_OP_NONE;
    atomic_set(&g_ota_busy, 0);
}

static void handle_ota_status(const deos_message_t *msg)
{
    if (msg->payload_len != 0U) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    struct deos_node_info_payload ni;
    memset(&ni, 0, sizeof(ni));
    (void)deos_network_get_node_info(msg->destination, &ni);

    struct deos_ota_status_payload st;
    memset(&st, 0, sizeof(st));

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    st.ota_state          = g_ota_state;
    st.last_error         = g_ota_last_err;
    st.bytes_written      = g_bytes_written;
    st.expected_size      = g_expected_size;
    st.active_session_src = g_session_src;
    if (g_upgrade_pending) {
        st.flags |= DEOS_OTA_STATUS_FLAG_UPGRADE_PENDING;
    }
    k_mutex_unlock(&g_ota_lock);

    st.flags |= DEOS_OTA_STATUS_FLAG_ENABLED;
    if (boot_is_img_confirmed()) {
        st.flags |= DEOS_OTA_STATUS_FLAG_CONFIRMED;
    }
    st.hw_type  = ni.hw_type;
    st.fw_major = ni.fw_version_major;
    st.fw_minor = ni.fw_version_minor;
    st.fw_patch = ni.fw_version_patch;

    (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, &st, (uint8_t)sizeof(st));
}

static void handle_ota_begin(const deos_message_t *msg, const struct deos_config *cfg)
{
    if (!is_allowed_ota_source(msg->source)) {
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (!is_disarmed_state(deos_state_get())) {
        LOG_WRN("OTA_BEGIN rejected: node state is %s (must be STANDBY/SAFE/FAULT)",
                deos_state_name(deos_state_get()));
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len != sizeof(struct deos_ota_begin_payload)) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    const uint32_t image_size     = deos_get_u32_le(&msg->payload[0]);
    const uint8_t target_node_id  = msg->payload[4];
    const uint8_t expected_hw     = msg->payload[5];
    const uint8_t begin_flags     = msg->payload[9];

    if (target_node_id != (uint8_t)cfg->node_id) {
        LOG_WRN("OTA_BEGIN rejected: target_node_id=0x%02X != local=0x%02X",
                target_node_id, cfg->node_id);
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_BAD_TARGET;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    struct deos_node_info_payload ni;
    memset(&ni, 0, sizeof(ni));
    (void)deos_network_get_node_info(cfg->node_id, &ni);
    if (expected_hw != ni.hw_type) {
        LOG_WRN("OTA_BEGIN rejected: hw_type=0x%02X != local=0x%02X",
                expected_hw, ni.hw_type);
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_BAD_TARGET;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    if (image_size == 0U || image_size > DEOS_OTA_SLOT1_SIZE) {
        LOG_WRN("OTA_BEGIN rejected: image_size=%u exceeds slot1=%u",
                (unsigned)image_size, (unsigned)DEOS_OTA_SLOT1_SIZE);
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_TOO_LARGE;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_OUT_OF_RANGE, NULL, 0U);
        return;
    }

    if (g_guard_cb && g_guard_cb(false, g_guard_ctx) != 0) {
        LOG_WRN("OTA_BEGIN rejected by application safety guard");
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_GUARD_REJECTED;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (!atomic_cas(&g_ota_busy, 0, 1)) {
        (void)deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0U);
        return;
    }

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    g_ota_state     = DEOS_OTA_STATE_ERASING;
    g_ota_last_err  = DEOS_OTA_ERR_NONE;
    g_session_src   = (uint8_t)msg->source;
    g_begin_flags   = begin_flags;
    g_expected_size = image_size;
    g_bytes_written = 0U;
    g_upgrade_pending = false;
    atomic_set(&g_ota_active, 1);
    k_mutex_unlock(&g_ota_lock);

    deos_dtc_set_inactive(DEOS_DTC_OTA_SESSION_REJECTED);

    g_pending_op.kind = DEOS_OTA_OP_BEGIN;
    g_pending_op.req  = *msg;
    k_work_submit_to_queue(&g_ota_wq, &g_pending_op.work);
}

static void handle_ota_data(const deos_message_t *msg)
{
    if (!is_allowed_ota_source(msg->source)) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len < (sizeof(struct deos_ota_data_hdr) + 1U) ||
        msg->payload_len > (sizeof(struct deos_ota_data_hdr) + DEOS_OTA_MAX_CHUNK_DATA)) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    const uint32_t offset      = deos_get_u32_le(&msg->payload[0]);
    const uint16_t rx_crc16    = deos_get_u16_le(&msg->payload[4]);
    const uint8_t *chunk_data  = &msg->payload[sizeof(struct deos_ota_data_hdr)];
    const uint8_t  chunk_len   = (uint8_t)(msg->payload_len - sizeof(struct deos_ota_data_hdr));

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    const uint8_t  cur_state = g_ota_state;
    const uint8_t  owner     = g_session_src;
    const uint32_t written   = g_bytes_written;
    const uint32_t expected  = g_expected_size;
    k_mutex_unlock(&g_ota_lock);

    if (cur_state != DEOS_OTA_STATE_RECEIVING) {
        send_data_offset_response(msg, DEOS_RESULT_NOT_READY, written);
        return;
    }
    if (owner != (uint8_t)msg->source) {
        send_data_offset_response(msg, DEOS_RESULT_BUSY, written);
        return;
    }

    const uint16_t calc_crc16 = compute_chunk_crc16(offset, chunk_data, chunk_len);
    if (calc_crc16 != rx_crc16) {
        LOG_WRN("OTA chunk CRC mismatch at offset %u (rx=0x%04X calc=0x%04X)",
                (unsigned)offset, rx_crc16, calc_crc16);
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_CRC_MISMATCH;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_CHUNK_CRC_ERR, DEOS_DTC_SEVERITY_WARNING);
        send_data_offset_response(msg, DEOS_RESULT_INVALID_PARAMETER, written);
        return;
    }

    /* Idempotent handling for retransmitted chunk whose ACK was lost */
    if (offset < written && (uint64_t)offset + chunk_len <= (uint64_t)written) {
        send_data_offset_response(msg, DEOS_RESULT_SUCCESS, written);
        return;
    }

    if (offset != written) {
        LOG_WRN("OTA chunk offset mismatch: got %u expected %u",
                (unsigned)offset, (unsigned)written);
        k_mutex_lock(&g_ota_lock, K_FOREVER);
        g_ota_last_err = DEOS_OTA_ERR_OFFSET_MISMATCH;
        k_mutex_unlock(&g_ota_lock);
        deos_dtc_raise(DEOS_DTC_OTA_BAD_OFFSET, DEOS_DTC_SEVERITY_WARNING);
        send_data_offset_response(msg, DEOS_RESULT_OUT_OF_RANGE, written);
        return;
    }

    if ((uint64_t)written + chunk_len > (uint64_t)expected) {
        send_data_offset_response(msg, DEOS_RESULT_OUT_OF_RANGE, written);
        return;
    }

    if (!atomic_cas(&g_ota_busy, 0, 1)) {
        send_data_offset_response(msg, DEOS_RESULT_BUSY, written);
        return;
    }

    g_pending_op.kind     = DEOS_OTA_OP_DATA;
    g_pending_op.req      = *msg;
    g_pending_op.offset   = offset;
    g_pending_op.data_len = chunk_len;
    memcpy(g_pending_op.data, chunk_data, chunk_len);
    k_work_submit_to_queue(&g_ota_wq, &g_pending_op.work);
}

static void handle_ota_finish(const deos_message_t *msg)
{
    if (!is_allowed_ota_source(msg->source)) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len != sizeof(struct deos_ota_finish_payload)) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    const uint8_t  cur_state = g_ota_state;
    const uint8_t  owner     = g_session_src;
    const uint32_t written   = g_bytes_written;
    const uint32_t expected  = g_expected_size;
    k_mutex_unlock(&g_ota_lock);

    if (cur_state != DEOS_OTA_STATE_RECEIVING) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_READY, NULL, 0U);
        return;
    }
    if (owner != (uint8_t)msg->source) {
        (void)deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0U);
        return;
    }
    if (written != expected || expected == 0U) {
        LOG_WRN("OTA_FINISH size mismatch: written=%u expected=%u",
                (unsigned)written, (unsigned)expected);
        (void)deos_send_response(msg, DEOS_RESULT_OUT_OF_RANGE, NULL, 0U);
        return;
    }

    if (!atomic_cas(&g_ota_busy, 0, 1)) {
        (void)deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0U);
        return;
    }

    g_pending_op.kind = DEOS_OTA_OP_FINISH;
    g_pending_op.req  = *msg;
    memcpy(g_pending_op.sha256, msg->payload, 32U);
    k_work_submit_to_queue(&g_ota_wq, &g_pending_op.work);
}

static void handle_ota_reboot(const deos_message_t *msg)
{
    if (!is_allowed_ota_source(msg->source)) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (!is_disarmed_state(deos_state_get())) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len != sizeof(struct deos_ota_reboot_payload)) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    const uint8_t cur_state = g_ota_state;
    k_mutex_unlock(&g_ota_lock);

    if (cur_state != DEOS_OTA_STATE_READY_TO_REBOOT) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_READY, NULL, 0U);
        return;
    }

    if (g_guard_cb && g_guard_cb(true, g_guard_ctx) != 0) {
        deos_dtc_raise(DEOS_DTC_OTA_SESSION_REJECTED, DEOS_DTC_SEVERITY_WARNING);
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    uint16_t delay_ms = deos_get_u16_le(&msg->payload[0]);
    if (delay_ms == 0U) {
        delay_ms = DEOS_OTA_DEFAULT_REBOOT_MS;
    } else if (delay_ms < DEOS_OTA_MIN_REBOOT_MS) {
        delay_ms = DEOS_OTA_MIN_REBOOT_MS;
    } else if (delay_ms > DEOS_OTA_MAX_REBOOT_MS) {
        delay_ms = DEOS_OTA_MAX_REBOOT_MS;
    }

    (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, NULL, 0U);
    (void)k_work_reschedule(&g_reboot_work, K_MSEC(delay_ms));
    LOG_INF("OTA reboot scheduled in %u ms", (unsigned)delay_ms);
}

static void handle_ota_confirm(const deos_message_t *msg)
{
    if (!is_allowed_ota_source(msg->source)) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len != 0U) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    int rc = deos_ota_confirm_image();
    if (rc != 0) {
        (void)deos_send_response(msg, DEOS_RESULT_INTERNAL_ERROR, NULL, 0U);
        return;
    }

    uint8_t confirmed = boot_is_img_confirmed() ? 1U : 0U;
    (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, &confirmed, 1U);
}

static void handle_ota_abort(const deos_message_t *msg)
{
    if (!is_allowed_ota_source(msg->source)) {
        (void)deos_send_response(msg, DEOS_RESULT_NOT_ALLOWED, NULL, 0U);
        return;
    }

    if (msg->payload_len != 0U) {
        (void)deos_send_response(msg, DEOS_RESULT_INVALID_PARAMETER, NULL, 0U);
        return;
    }

    if (atomic_get(&g_ota_busy) != 0) {
        (void)deos_send_response(msg, DEOS_RESULT_BUSY, NULL, 0U);
        return;
    }

    (void)k_work_cancel_delayable(&g_reboot_work);

    k_mutex_lock(&g_ota_lock, K_FOREVER);
    g_ota_state       = DEOS_OTA_STATE_IDLE;
    g_ota_last_err    = DEOS_OTA_ERR_ABORTED;
    g_session_src     = DEOS_NODE_INVALID;
    g_expected_size   = 0U;
    g_bytes_written   = 0U;
    g_upgrade_pending = false;
    atomic_set(&g_ota_active, 0);
    k_mutex_unlock(&g_ota_lock);

    LOG_WRN("OTA session aborted by 0x%02X", msg->source);
    (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, NULL, 0U);
}

int deos_ota_init(void)
{
    if (g_ota_inited) {
        return 0;
    }

    k_mutex_init(&g_ota_lock);
    k_work_init(&g_pending_op.work, ota_worker_handler);
    k_work_init_delayable(&g_reboot_work, reboot_work_handler);
    k_work_queue_init(&g_ota_wq);
    k_work_queue_start(&g_ota_wq, g_ota_wq_stack,
                       K_THREAD_STACK_SIZEOF(g_ota_wq_stack),
                       K_PRIO_PREEMPT(CONFIG_DEOS_OTA_WORKQ_PRIORITY),
                       NULL);
    k_thread_name_set(&g_ota_wq.thread, "deos_ota_wq");

    g_ota_inited = true;

    if (!boot_is_img_confirmed()) {
        LOG_WRN("MCUboot slot0 image is UNCONFIRMED (test boot). Call OTA_CONFIRM to keep.");
    } else {
        LOG_INF("DEOS OTA ready (slot1=%u B, slot0 confirmed)", (unsigned)DEOS_OTA_SLOT1_SIZE);
    }
    return 0;
}

void deos_ota_set_guard_cb(deos_ota_guard_cb_t cb, void *ctx)
{
    g_guard_cb  = cb;
    g_guard_ctx = ctx;
}

bool deos_ota_is_active(void)
{
    return (atomic_get(&g_ota_active) != 0);
}

bool deos_ota_is_image_confirmed(void)
{
    return boot_is_img_confirmed();
}

int deos_ota_confirm_image(void)
{
    if (boot_is_img_confirmed()) {
        return 0;
    }

    int rc = boot_write_img_confirmed();
    if (rc != 0) {
        LOG_ERR("boot_write_img_confirmed failed: %d", rc);
        deos_dtc_raise(DEOS_DTC_OTA_FLASH_WRITE_ERR, DEOS_DTC_SEVERITY_ERROR);
        return rc;
    }

    atomic_set(&g_auto_confirm_done, 1);
    deos_dtc_set_inactive(DEOS_DTC_OTA_ROLLBACK_DETECTED);
    LOG_INF("MCUboot slot0 image CONFIRMED permanently");
    return 0;
}

void deos_ota_tick(void)
{
#if (CONFIG_DEOS_OTA_AUTO_CONFIRM_MS > 0)
    if (atomic_get(&g_auto_confirm_done) != 0 || boot_is_img_confirmed()) {
        return;
    }

    if (deos_state_get() == DEOS_STATE_STANDBY) {
        const int64_t now = k_uptime_get();
        if (g_standby_since_ms < 0) {
            g_standby_since_ms = now;
        } else if ((now - g_standby_since_ms) >= (int64_t)CONFIG_DEOS_OTA_AUTO_CONFIRM_MS) {
            (void)deos_ota_confirm_image();
        }
    } else {
        g_standby_since_ms = -1;
    }
#else
    ARG_UNUSED(g_standby_since_ms);
    ARG_UNUSED(g_auto_confirm_done);
#endif
}

int deos_ota_handle_message(const deos_message_t *msg)
{
    const struct deos_config *cfg = deos_get_config();
    if (!msg || !cfg) {
        return -EINVAL;
    }

    /* OTA is strictly unicast-only */
    if (is_broadcast_dest(msg->destination)) {
        return 0;
    }

    /* Only primary physical MCU node supports OTA (not virtual hosted nodes) */
    if (msg->destination != cfg->node_id) {
        if (msg->message_class == DEOS_CLASS_REQUEST ||
            msg->message_class == DEOS_CLASS_COMMAND) {
            (void)deos_send_response(msg, DEOS_RESULT_UNSUPPORTED, NULL, 0U);
        }
        return -ENOTSUP;
    }

    if (msg->message_class == DEOS_CLASS_REQUEST && msg->command == DEOS_CMD_OTA_STATUS) {
        handle_ota_status(msg);
        return 0;
    }

    if (msg->message_class != DEOS_CLASS_COMMAND) {
        return 0;
    }

    switch (msg->command) {
    case DEOS_CMD_OTA_BEGIN:
        handle_ota_begin(msg, cfg);
        return 0;
    case DEOS_CMD_OTA_DATA:
        handle_ota_data(msg);
        return 0;
    case DEOS_CMD_OTA_FINISH:
        handle_ota_finish(msg);
        return 0;
    case DEOS_CMD_OTA_REBOOT:
        handle_ota_reboot(msg);
        return 0;
    case DEOS_CMD_OTA_CONFIRM:
        handle_ota_confirm(msg);
        return 0;
    case DEOS_CMD_OTA_ABORT:
        handle_ota_abort(msg);
        return 0;
    default:
        (void)deos_send_response(msg, DEOS_RESULT_UNSUPPORTED, NULL, 0U);
        return -ENOTSUP;
    }
}

#else /* !CONFIG_DEOS_OTA */

int deos_ota_init(void)
{
    return 0;
}

void deos_ota_set_guard_cb(deos_ota_guard_cb_t cb, void *ctx)
{
    ARG_UNUSED(cb);
    ARG_UNUSED(ctx);
}

bool deos_ota_is_active(void)
{
    return false;
}

bool deos_ota_is_image_confirmed(void)
{
    return true;
}

int deos_ota_confirm_image(void)
{
    return -ENOTSUP;
}

void deos_ota_tick(void)
{
}

int deos_ota_handle_message(const deos_message_t *msg)
{
    if (!msg) {
        return -EINVAL;
    }
    if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
        msg->destination == DEOS_NODE_CAN_BROADCAST) {
        return 0;
    }

    if (msg->message_class == DEOS_CLASS_REQUEST && msg->command == DEOS_CMD_OTA_STATUS) {
        struct deos_node_info_payload ni;
        memset(&ni, 0, sizeof(ni));
        (void)deos_network_get_node_info(msg->destination, &ni);

        struct deos_ota_status_payload st;
        memset(&st, 0, sizeof(st));
        st.hw_type  = ni.hw_type;
        st.fw_major = ni.fw_version_major;
        st.fw_minor = ni.fw_version_minor;
        st.fw_patch = ni.fw_version_patch;
        (void)deos_send_response(msg, DEOS_RESULT_SUCCESS, &st, (uint8_t)sizeof(st));
        return 0;
    }

    if (msg->message_class == DEOS_CLASS_COMMAND) {
        (void)deos_send_response(msg, DEOS_RESULT_UNSUPPORTED, NULL, 0U);
    }
    return -ENOTSUP;
}

#endif /* CONFIG_DEOS_OTA */
