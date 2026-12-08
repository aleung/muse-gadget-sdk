/* Stage 3.20 (fridge diagnostics): see muse_boot_diag.h. The stage trail
 * lives in its own NVS namespace; the snapshots live in RAM (early() runs
 * on every boot before health can be read). */

#include "muse_boot_diag.h"

#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"

static const char *TAG = "boot_diag";
#define DIAG_NS "fridge_diag"

static int s_prev_reset_reason = -1;
static int s_prev_stage = -1;
static nvs_handle_t s_nvs;

void muse_boot_diag_early(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (nvs_open(DIAG_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        s_nvs = 0;
        return;
    }
    uint8_t stage;
    if (nvs_get_u8(s_nvs, "stage", &stage) == ESP_OK) {
        s_prev_stage = stage;
    }
    s_prev_reset_reason = (int)esp_reset_reason();
    nvs_set_u8(s_nvs, "stage", MUSE_BOOT_STAGE_STARTED);
    nvs_commit(s_nvs);
    ESP_LOGI(TAG, "prev boot: reset_reason=%d last_stage=%d",
             s_prev_reset_reason, s_prev_stage);
#endif
}

void muse_boot_diag_stage(uint8_t stage)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    nvs_set_u8(s_nvs, "stage", stage);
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
