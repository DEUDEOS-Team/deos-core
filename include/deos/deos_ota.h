#ifndef DEOS_OTA_H
#define DEOS_OTA_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Application safety guard invoked before starting OTA or rebooting.
 *
 * @param is_reboot false during OTA_BEGIN, true during OTA_REBOOT.
 * @param ctx       User context registered with deos_ota_set_guard_cb().
 * @return 0 to allow the operation, negative errno to reject it.
 */
typedef int (*deos_ota_guard_cb_t)(bool is_reboot, void *ctx);

/**
 * @brief Register an optional application-level safety guard callback.
 *
 * Actuator ECUs should verify motors/outputs are disabled and safe before
 * allowing OTA_BEGIN or OTA_REBOOT.
 */
void deos_ota_set_guard_cb(deos_ota_guard_cb_t cb, void *ctx);

/**
 * @brief Returns true while an OTA session is actively erasing, receiving,
 *        verifying, or awaiting reboot (used to lock out READY/ACTIVE/CALIBRATING).
 */
bool deos_ota_is_active(void);

/**
 * @brief Returns true if the running MCUboot slot0 image is permanently confirmed.
 */
bool deos_ota_is_image_confirmed(void);

/**
 * @brief Permanently confirm the currently running MCUboot slot0 image.
 *
 * @return 0 on success, -ENOTSUP when CONFIG_DEOS_OTA is disabled, or negative errno.
 */
int deos_ota_confirm_image(void);

/**
 * @brief Periodic cooperative tick (handles optional CONFIG_DEOS_OTA_AUTO_CONFIRM_MS).
 *
 * Note: OTA sessions intentionally have NO inactivity timeout so operators may
 * execute BEGIN / DATA / FINISH / REBOOT / CONFIRM step-by-step from a UI.
 */
void deos_ota_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* DEOS_OTA_H */
