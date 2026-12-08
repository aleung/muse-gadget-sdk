#pragma once

/* Fridge boot forensics (stage 3.20, extended 3.21) for the
 * unplug-reboot hang (device-log 2026-12-07/08: unplug, minutes of
 * normal battery running, self-reboot, that boot never comes up —
 * four occurrences).
 *
 * Everything the NEXT boot needs is snapshotted at
 * muse_boot_diag_early() (near the top of muse_app_run) BEFORE the new
 * boot overwrites it, and reported by device.health as prev_*:
 *
 * - prev_reset_reason: the previous boot's own esp_reset_reason(),
 *   saved by that boot into NVS ("boot_rr", double-buffered). 3.20
 *   kept it in RAM only, so the power cut that rescues a hung boot
 *   erased exactly the value that mattered (2026-12-08 post-mortem).
 * - prev_boot_stage: how far the previous boot got (stage trail in
 *   NVS, advanced by muse_boot_diag_stage(), monotonic per boot).
 * - prev_pull_fail: the previous boot's last frame-pull failure code.
 * - prev_ui_alive_s: the previous boot's UI-task heartbeat — the UI
 *   loop writes its uptime (seconds) to NVS at most every 15 s, so
 *   the snapshot says how long that boot's UI task kept cycling
 *   (the boot animation's blinking dots are its visible form).
 *
 * Behaviour is unchanged; on non-fridge builds every entry point is
 * a no-op. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot stages recorded in NVS as the boot progresses (monotonic). */
#define MUSE_BOOT_STAGE_STARTED      0   /* muse_app_run entered, trail reset */
#define MUSE_BOOT_STAGE_UI_UP        1   /* muse_ui_start() returned */
#define MUSE_BOOT_STAGE_WIFI_UP      2   /* muse_wifi_apply() returned */
#define MUSE_BOOT_STAGE_MANIFEST     3   /* view manifest fetched + parsed */
#define MUSE_BOOT_STAGE_FRAME_FETCHED 4  /* a frame fetch completed ok */
#define MUSE_BOOT_STAGE_PRESENTING   5   /* present_image() entered */
#define MUSE_BOOT_STAGE_PRESENTED    6   /* first frame on the panel */

void muse_boot_diag_early(void);
void muse_boot_diag_stage(uint8_t stage);
/* Record the current boot's latest pull failure (short code string,
 * e.g. "manifest_transport", "out_of_memory"); the next boot reports
 * it as prev_pull_fail. */
void muse_boot_diag_fail(const char *code);
/* UI-task heartbeat: call once per UI loop iteration; throttled
 * internally to one NVS write per 15 s. */
void muse_boot_diag_ui_beat(void);
/* The previous boot's esp_reset_reason() (= how the boot before it
 * ended); -1 when no earlier boot left a record. */
int muse_boot_diag_prev_reset_reason(void);
/* Last stage the previous boot reached (MUSE_BOOT_STAGE_*), or -1. */
int muse_boot_diag_prev_stage(void);
/* The previous boot's last pull failure code, or NULL when none. */
const char *muse_boot_diag_prev_fail(void);
/* Seconds into the previous boot when its UI task last proved it was
 * cycling; -1 when no earlier boot left a heartbeat. */
int muse_boot_diag_prev_ui_alive_s(void);

#ifdef __cplusplus
}
#endif
