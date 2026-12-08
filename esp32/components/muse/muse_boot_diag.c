/* Fridge boot forensics: see muse_boot_diag.h. The durable records
 * live in their own NVS namespace; early() snapshots the previous
 * boot's records into RAM before this boot overwrites them, and
 * device.health reads the snapshots. */

#include "muse_boot_diag.h"

#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "boot_diag";
#define DIAG_NS "fridge_diag"
#define UI_BEAT_MIN_US (15LL * 1000000)

static int s_prev_reset_reason = -1;
static int s_prev_stage = -1;
static char s_prev_fail[24];
static int s_prev_ui_alive_s = -1;
static uint8_t s_stage;
static int64_t s_last_beat_write_us;
static nvs_handle_t s_nvs;

void muse_boot_diag_early(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (nvs_open(DIAG_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        s_nvs = 0;
        return;
    }
    /* Snapshot the previous boot's records first... */
    uint8_t stage;
    if (nvs_get_u8(s_nvs, "stage", &stage) == ESP_OK) {
        s_prev_stage = stage;
    }
    int32_t rr;
    if (nvs_get_i32(s_nvs, "boot_rr", &rr) == ESP_OK) {
        s_prev_reset_reason = rr;
    }
    size_t n = sizeof(s_prev_fail);
    if (nvs_get_str(s_nvs, "fail", s_prev_fail, &n) != ESP_OK) {
        s_prev_fail[0] = '\0';
    }
    uint32_t ui_s;
    if (nvs_get_u32(s_nvs, "ui_s", &ui_s) == ESP_OK) {
        s_prev_ui_alive_s = (int)ui_s;
    }
    /* ...then start this boot's records. */
    s_stage = MUSE_BOOT_STAGE_STARTED;
    nvs_set_u8(s_nvs, "stage", s_stage);
    nvs_set_i32(s_nvs, "boot_rr", (int32_t)esp_reset_reason());
    nvs_set_str(s_nvs, "fail", "");
    nvs_set_u32(s_nvs, "ui_s", 0);
    nvs_commit(s_nvs);
    ESP_LOGI(TAG, "prev boot: reset_reason=%d last_stage=%d fail=%s ui_alive=%d",
             s_prev_reset_reason, s_prev_stage,
             s_prev_fail[0] ? s_prev_fail : "-", s_prev_ui_alive_s);
#endif
}

void muse_boot_diag_stage(uint8_t stage)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs || stage <= s_stage) {
        return;   /* the trail only moves forward within a boot */
    }
    s_stage = stage;
    nvs_set_u8(s_nvs, "stage", stage);
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_fail(const char *code)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs || !code || !code[0]) {
        return;
    }
    nvs_set_str(s_nvs, "fail", code);
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_ui_beat(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_beat_write_us < UI_BEAT_MIN_US) {
        return;
    }
    s_last_beat_write_us = now;
    nvs_set_u32(s_nvs, "ui_s", (uint32_t)(now / 1000000));
    nvs_commit(s_nvs);
#endif
}

int muse_boot_diag_prev_reset_reason(void)
{
    return s_prev_reset_reason;
}

int muse_boot_diag_prev_stage(void)
{
    return s_prev_stage;
}

const char *muse_boot_diag_prev_fail(void)
{
    return s_prev_fail[0] ? s_prev_fail : NULL;
}

int muse_boot_diag_prev_ui_alive_s(void)
{
    return s_prev_ui_alive_s;
}
