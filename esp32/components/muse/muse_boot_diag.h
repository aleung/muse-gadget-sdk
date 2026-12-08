#pragma once

/* Stage 3.20 (fridge diagnostics): boot forensics for the unplug-reboot
 * hang (device-log 2026-12-07: unplug, minutes of normal battery running,
 * self-reboot, boot frozen at the animation — three occurrences, reset
 * cause never captured because the hung boot is unreachable and Leo's
 * power cut overwrites esp_reset_reason() with POWERON).
 *
 * muse_boot_diag_early() runs near the top of muse_app_run: it snapshots
 * this boot's esp_reset_reason() (= why the previous boot ended) and the
 * stage the previous boot reached (kept in NVS) into RAM, then restarts
 * the stage trail. muse_boot_diag_stage() advances the trail as the boot
 * progresses. device.health reports both snapshots as prev_reset_reason /
 * prev_boot_stage, so after Leo power-cycles a hung board, the next
 * healthy boot still tells us how the hung one started and where it
 * stopped. Behaviour is unchanged; on non-fridge builds every entry
 * point is a no-op. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot stages recorded in NVS as the boot progresses. */
#define MUSE_BOOT_STAGE_STARTED 0   /* muse_app_run entered, trail reset */
#define MUSE_BOOT_STAGE_UI_UP   1   /* muse_ui_start() returned */
#define MUSE_BOOT_STAGE_WIFI_UP 2   /* muse_wifi_apply() returned */
#define MUSE_BOOT_STAGE_FRAME   3   /* first pulled frame presented */

void muse_boot_diag_early(void);
void muse_boot_diag_stage(uint8_t stage);
/* esp_reset_reason() of this boot (= how the previous boot ended);
 * -1 when early() has not run. */
int muse_boot_diag_prev_reset_reason(void);
/* Last stage the previous boot reached (MUSE_BOOT_STAGE_*), or -1 when
 * no earlier boot left a trail (first boot on this firmware). */
int muse_boot_diag_prev_stage(void);

#ifdef __cplusplus
}
#endif
