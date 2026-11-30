#ifndef DEOS_STORAGE_H
#define DEOS_STORAGE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum single record payload size supported by deos_storage (static buffer, no heap) */
#define DEOS_STORAGE_MAX_RECORD_LEN 128U

/**
 * @brief Initialize persistent storage (Zephyr NVS on storage_partition).
 *
 * Safe to call multiple times (idempotent). Returns -ENOTSUP when CONFIG_NVS
 * is disabled in the application's prj.conf.
 *
 * @return 0 on success, negative errno on failure.
 */
int deos_storage_init(void);

/**
 * @brief Check whether persistent storage is initialized and ready.
 */
bool deos_storage_is_ready(void);

/**
 * @brief Persist a record with magic, schema version, and IEEE CRC32 integrity check.
 *
 * @param key_id         Unique 16-bit NVS key (e.g. routine_id or domain key).
 * @param schema_version Caller-defined schema version for forward/backward compatibility.
 * @param data           Pointer to payload bytes.
 * @param len            Payload length in bytes (1..DEOS_STORAGE_MAX_RECORD_LEN).
 * @return 0 on success, negative errno on failure.
 */
int deos_storage_save(uint16_t key_id, uint16_t schema_version,
                      const void *data, size_t len);

/**
 * @brief Load and validate a persisted record (magic + schema_version + length + CRC32).
 *
 * @param key_id                  Unique 16-bit NVS key.
 * @param expected_schema_version Expected schema version.
 * @param out_data                Destination buffer.
 * @param expected_len            Expected payload length in bytes.
 * @return 0 on valid load, -ENOENT if missing, -EBADMSG if corrupt/CRC mismatch,
 *         or other negative errno.
 */
int deos_storage_load(uint16_t key_id, uint16_t expected_schema_version,
                      void *out_data, size_t expected_len);

/**
 * @brief Delete a persisted record from storage.
 *
 * @param key_id Unique 16-bit NVS key.
 * @return 0 on success, negative errno on failure.
 */
int deos_storage_delete(uint16_t key_id);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_STORAGE_H */
