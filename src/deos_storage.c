#include <deos/deos_storage.h>
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(deos_storage, LOG_LEVEL_INF);

#if defined(CONFIG_NVS) && DT_NODE_EXISTS(DT_NODELABEL(storage_partition))

#include <zephyr/drivers/flash.h>
#include <zephyr/fs/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>

#define DEOS_STORAGE_MAGIC 0x44454F53U /* "DEOS" */
#define NVS_PARTITION      storage_partition
#define NVS_PARTITION_DEV  FIXED_PARTITION_DEVICE(NVS_PARTITION)
#define NVS_PARTITION_OFF  FIXED_PARTITION_OFFSET(NVS_PARTITION)
#define NVS_PARTITION_SIZE FIXED_PARTITION_SIZE(NVS_PARTITION)

struct deos_storage_header {
    uint32_t magic;
    uint16_t schema_version;
    uint16_t payload_len;
    uint32_t crc32;
} __attribute__((packed));

static struct nvs_fs g_nvs;
static struct k_mutex g_storage_lock;
static bool g_storage_ready = false;
static bool g_lock_inited = false;
static uint8_t g_record_buf[sizeof(struct deos_storage_header) + DEOS_STORAGE_MAX_RECORD_LEN];

int deos_storage_init(void)
{
    if (!g_lock_inited) {
        k_mutex_init(&g_storage_lock);
        g_lock_inited = true;
    }

    k_mutex_lock(&g_storage_lock, K_FOREVER);
    if (g_storage_ready) {
        k_mutex_unlock(&g_storage_lock);
        return 0;
    }

    const struct device *flash_dev = NVS_PARTITION_DEV;
    if (!device_is_ready(flash_dev)) {
        k_mutex_unlock(&g_storage_lock);
        LOG_ERR("Flash device not ready for NVS");
        return -ENODEV;
    }

    struct flash_pages_info info;
    int rc = flash_get_page_info_by_offs(flash_dev, NVS_PARTITION_OFF, &info);
    if (rc != 0) {
        k_mutex_unlock(&g_storage_lock);
        LOG_ERR("Failed to get flash page info: %d", rc);
        return rc;
    }

    g_nvs.flash_device = flash_dev;
    g_nvs.offset       = NVS_PARTITION_OFF;
    g_nvs.sector_size  = info.size;
    g_nvs.sector_count = (uint16_t)(NVS_PARTITION_SIZE / info.size);
    if (g_nvs.sector_count < 2U) {
        k_mutex_unlock(&g_storage_lock);
        LOG_ERR("NVS partition too small (%u sectors)", g_nvs.sector_count);
        return -ENOSPC;
    }

    rc = nvs_mount(&g_nvs);
    if (rc != 0) {
        k_mutex_unlock(&g_storage_lock);
        LOG_ERR("nvs_mount failed: %d", rc);
        return rc;
    }

    g_storage_ready = true;
    k_mutex_unlock(&g_storage_lock);
    LOG_INF("DEOS NVS storage mounted (%u sectors x %u B @ 0x%x)",
            g_nvs.sector_count, g_nvs.sector_size, (unsigned int)g_nvs.offset);
    return 0;
}

bool deos_storage_is_ready(void)
{
    return g_storage_ready;
}

int deos_storage_save(uint16_t key_id, uint16_t schema_version,
                      const void *data, size_t len)
{
    if (!data || len == 0 || len > DEOS_STORAGE_MAX_RECORD_LEN) {
        return -EINVAL;
    }
    if (!g_storage_ready) {
        return -ENODEV;
    }

    k_mutex_lock(&g_storage_lock, K_FOREVER);

    struct deos_storage_header hdr;
    hdr.magic          = DEOS_STORAGE_MAGIC;
    hdr.schema_version = schema_version;
    hdr.payload_len    = (uint16_t)len;
    hdr.crc32          = crc32_ieee((const uint8_t *)data, len);

    memcpy(g_record_buf, &hdr, sizeof(hdr));
    memcpy(g_record_buf + sizeof(hdr), data, len);

    size_t total_len = sizeof(hdr) + len;
    ssize_t wr = nvs_write(&g_nvs, key_id, g_record_buf, total_len);
    k_mutex_unlock(&g_storage_lock);

    if (wr < 0) {
        LOG_ERR("NVS write failed (key=0x%04X): %d", key_id, (int)wr);
        return (int)wr;
    }
    /* nvs_write returns 0 if identical data is already stored, or total_len on write */
    return 0;
}

int deos_storage_load(uint16_t key_id, uint16_t expected_schema_version,
                      void *out_data, size_t expected_len)
{
    if (!out_data || expected_len == 0 || expected_len > DEOS_STORAGE_MAX_RECORD_LEN) {
        return -EINVAL;
    }
    if (!g_storage_ready) {
        return -ENODEV;
    }

    size_t expected_total = sizeof(struct deos_storage_header) + expected_len;

    k_mutex_lock(&g_storage_lock, K_FOREVER);
    ssize_t rd = nvs_read(&g_nvs, key_id, g_record_buf, expected_total);
    if (rd == -ENOENT) {
        k_mutex_unlock(&g_storage_lock);
        return -ENOENT;
    }
    if (rd != (ssize_t)expected_total) {
        k_mutex_unlock(&g_storage_lock);
        LOG_WRN("NVS record size mismatch (key=0x%04X, got=%d, exp=%u)",
                key_id, (int)rd, (unsigned int)expected_total);
        return -EBADMSG;
    }

    struct deos_storage_header hdr;
    memcpy(&hdr, g_record_buf, sizeof(hdr));

    const uint8_t *payload = g_record_buf + sizeof(hdr);
    uint32_t calc_crc = crc32_ieee(payload, expected_len);

    if (hdr.magic != DEOS_STORAGE_MAGIC ||
        hdr.schema_version != expected_schema_version ||
        hdr.payload_len != (uint16_t)expected_len ||
        hdr.crc32 != calc_crc) {
        k_mutex_unlock(&g_storage_lock);
        LOG_WRN("NVS record corrupt (key=0x%04X, magic=0x%08X, ver=%u, crc=0x%08X/0x%08X)",
                key_id, hdr.magic, hdr.schema_version, hdr.crc32, calc_crc);
        return -EBADMSG;
    }

    memcpy(out_data, payload, expected_len);
    k_mutex_unlock(&g_storage_lock);
    return 0;
}

int deos_storage_delete(uint16_t key_id)
{
    if (!g_storage_ready) {
        return -ENODEV;
    }
    k_mutex_lock(&g_storage_lock, K_FOREVER);
    int rc = nvs_delete(&g_nvs, key_id);
    k_mutex_unlock(&g_storage_lock);
    return rc;
}

#else /* !CONFIG_NVS */

int deos_storage_init(void)
{
    return -ENOTSUP;
}

bool deos_storage_is_ready(void)
{
    return false;
}

int deos_storage_save(uint16_t key_id, uint16_t schema_version,
                      const void *data, size_t len)
{
    ARG_UNUSED(key_id);
    ARG_UNUSED(schema_version);
    ARG_UNUSED(data);
    ARG_UNUSED(len);
    return -ENOTSUP;
}

int deos_storage_load(uint16_t key_id, uint16_t expected_schema_version,
                      void *out_data, size_t expected_len)
{
    ARG_UNUSED(key_id);
    ARG_UNUSED(expected_schema_version);
    ARG_UNUSED(out_data);
    ARG_UNUSED(expected_len);
    return -ENOTSUP;
}

int deos_storage_delete(uint16_t key_id)
{
    ARG_UNUSED(key_id);
    return -ENOTSUP;
}

#endif /* CONFIG_NVS */
