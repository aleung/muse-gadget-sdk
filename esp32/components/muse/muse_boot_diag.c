/* Fridge boot forensics: see muse_boot_diag.h. Durable records live
 * in the "fridge_diag" NVS namespace. Current-boot records are
 * written as events happen; early() snapshots the ended boot into
 * RAM, pushes it into the 4-deep history ring, resets the records,
 * and records this boot's start environment. */

#include "muse_boot_diag.h"

#include <string.h>
#include <time.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "boards/waveshare_s3_epaper_397_i2c.h"

static const char *TAG = "boot_diag";
#define DIAG_NS "fridge_diag"
#define BEAT_MIN_US (15LL * 1000000)
#define NONE32 0xFFFFFFFFu

/* Waveshare 3.97 board facts (boards/board_waveshare_s3_epaper_397.c
 * and boards/waveshare_s3_epaper_397_i2c.h). */
#define AXP_ADDR 0x34
#define AXP_REG_STATUS1 0x00
#define AXP_REG_STATUS2 0x01
#define AXP_REG_VBAT_H 0x34
#define AXP_REG_IRQ1 0x48
#define AXP_REG_BAT_PCT 0xA4
/* Stage 3.25: TG28 power-on / power-off status and configuration.
 * REG20 is rewritten at every PMIC power-on (System Reset); REG21
 * latches power-off sources and clears only on a full PMIC POR.
 * All reads here are read-only — nothing writes these registers. */
#define AXP_REG_PWRON 0x20
#define AXP_REG_PWROFF 0x21
#define AXP_REG_CFG_BASE 0x22   /* REG22-REG27 */
#define RTC_ADDR 0x51
#define I2C_SDA_GPIO 41
#define I2C_SCL_GPIO 42
#define EPD_BUSY_GPIO 3

static muse_boot_rec_t s_prev;
static muse_boot_rec_t s_env;
static muse_boot_rec_t s_ring[4];
static int s_ring_n;
static bool s_have_prev;
static uint8_t s_stage;
static uint8_t s_wait;
static int64_t s_last_ui_beat_us;
static int64_t s_last_pull_beat_us;
static uint32_t s_min_free;
static bool s_shtc3_noted;
static nvs_handle_t s_nvs;
/* Stage 3.25: full-refresh counters, [0]=frame awake, [1]=frame
 * paused, [2]=strip awake, [3]=strip paused. Loaded at early(),
 * persisted on every count. */
static uint32_t s_ff[4];
static const char *const s_ff_keys[4] = {"ff_fa", "ff_fp", "ff_sa", "ff_sp"};

static bool axp_read(uint8_t reg, uint8_t *value)
{
    return ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, value, 1);
}

static void rec_defaults(muse_boot_rec_t *r)
{
    memset(r, 0, sizeof(*r));
    r->rr = -1;
    r->stage = 0xFF;
    r->pmic_s1 = r->pmic_s2 = r->pmic_soc = 0xFF;
    r->pmic_irq[0] = r->pmic_irq[1] = r->pmic_irq[2] = 0xFF;
    r->pmic_pwron = r->pmic_pwroff = 0xFF;
    memset(r->pmic_cfg, 0xFF, sizeof(r->pmic_cfg));
    r->pmic_mv = 0xFFFF;
    r->bus = 0xFF;
    r->busy = 0xFF;
    memset(r->rtc, 0xFF, sizeof(r->rtc));
    r->ui_s = r->pull_s = r->pull_start_s = r->fetch_begin_s = NONE32;
}

/* This boot's start environment: bus levels first (a slave left
 * holding SDA by the power event is the state-inheritance suspect),
 * then the PMIC and RTC through the driver. Read-only, except that
 * a stuck-low SDA earns one driver-level recovery attempt (a PMIC
 * status read) whose outcome is recorded. */
static void record_env(void)
{
    rec_defaults(&s_env);
    s_env.rr = (int16_t)esp_reset_reason();

    int sda = gpio_get_level(I2C_SDA_GPIO);
    int scl = gpio_get_level(I2C_SCL_GPIO);
    uint8_t bus = (uint8_t)((sda ? 0x01 : 0) | (scl ? 0x02 : 0));

    /* Stage 3.23: board init already ran a bit-banged 9-clock
     * recovery before the I2C driver existed and left its outcome in
     * ws397_bus_pre_recovery (same boot, so RAM carries it safely
     * across this span — nothing here has to survive a power cut).
     * Fold it into the same bits the driver-level attempt below
     * uses: bit2 attempted, bit3 SDA high again. */
    uint8_t pre = ws397_bus_pre_recovery;
    if (pre != 0xFF) {
        if (pre & 0x02) bus |= 0x04;
        if (pre & 0x04) bus |= 0x08;
    }

    uint8_t s1 = 0;
    bool pmic_ok = axp_read(AXP_REG_STATUS1, &s1);
    if (!sda) {
        bus |= 0x04;   /* recovery attempted (the read above) */
        if (gpio_get_level(I2C_SDA_GPIO)) {
            bus |= 0x08;
        }
    }
    s_env.bus = bus;

    /* The panel BUSY pin is not configured yet at this point; read
     * it as a plain input (the display driver reconfigures it when
     * it starts). */
    gpio_config_t busy_cfg = {
        .pin_bit_mask = 1ULL << EPD_BUSY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&busy_cfg) == ESP_OK) {
        s_env.busy = (uint8_t)gpio_get_level(EPD_BUSY_GPIO);
    }

    if (pmic_ok) {
        uint8_t v = 0, hi = 0, lo = 0;
        s_env.pmic_s1 = s1;
        if (axp_read(AXP_REG_STATUS2, &v)) s_env.pmic_s2 = v;
        if (axp_read(AXP_REG_VBAT_H, &hi) &&
            axp_read((uint8_t)(AXP_REG_VBAT_H + 1), &lo)) {
            s_env.pmic_mv = (uint16_t)(((hi & 0x1F) << 8) | lo);
        }
        if (axp_read(AXP_REG_BAT_PCT, &v)) s_env.pmic_soc = v;
        for (int i = 0; i < 3; i++) {
            if (axp_read((uint8_t)(AXP_REG_IRQ1 + i), &v)) {
                s_env.pmic_irq[i] = v;
            }
        }
        /* Stage 3.25: power-on source, latched power-off sources,
         * and the power-off configuration block (REG20/21/22-27). */
        if (axp_read(AXP_REG_PWRON, &v)) s_env.pmic_pwron = v;
        if (axp_read(AXP_REG_PWROFF, &v)) s_env.pmic_pwroff = v;
        for (int i = 0; i < 6; i++) {
            if (axp_read((uint8_t)(AXP_REG_CFG_BASE + i), &v)) {
                s_env.pmic_cfg[i] = v;
            }
        }
    }
    uint8_t reg0 = 0x00;
    uint8_t rtc[7];
    if (ws397_i2c_transmit_receive(RTC_ADDR, &reg0, 1, rtc, sizeof(rtc))) {
        memcpy(s_env.rtc, rtc, sizeof(rtc));
    }

    nvs_set_u8(s_nvs, "e_s1", s_env.pmic_s1);
    nvs_set_u8(s_nvs, "e_s2", s_env.pmic_s2);
    nvs_set_blob(s_nvs, "e_irq", s_env.pmic_irq, sizeof(s_env.pmic_irq));
    nvs_set_u8(s_nvs, "e_pwrn", s_env.pmic_pwron);
    nvs_set_u8(s_nvs, "e_poff", s_env.pmic_pwroff);
    nvs_set_blob(s_nvs, "e_cfg", s_env.pmic_cfg, sizeof(s_env.pmic_cfg));
    nvs_set_u16(s_nvs, "e_mv", s_env.pmic_mv);
    nvs_set_u8(s_nvs, "e_soc", s_env.pmic_soc);
    nvs_set_u8(s_nvs, "e_bus", s_env.bus);
    nvs_set_u8(s_nvs, "e_busy", s_env.busy);
    nvs_set_blob(s_nvs, "e_rtc", s_env.rtc, sizeof(s_env.rtc));
}

void muse_boot_diag_early(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (nvs_open(DIAG_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        s_nvs = 0;
        return;
    }
    /* Snapshot the ended boot's records. */
    rec_defaults(&s_prev);
    uint8_t u8v;
    int32_t i32v;
    uint32_t u32v;
    size_t n;
    bool existed = nvs_get_i32(s_nvs, "boot_rr", &i32v) == ESP_OK;
    if (existed) {
        s_prev.rr = (int16_t)i32v;
    }
    if (nvs_get_u8(s_nvs, "stage", &u8v) == ESP_OK) {
        s_prev.stage = u8v;
        existed = true;
    }
    if (nvs_get_u8(s_nvs, "wait", &u8v) == ESP_OK) s_prev.wait = u8v;
    n = sizeof(s_prev.fail);
    if (nvs_get_str(s_nvs, "fail", s_prev.fail, &n) != ESP_OK) {
        s_prev.fail[0] = '\0';
    }
    n = sizeof(s_prev.p_last);
    if (nvs_get_str(s_nvs, "p_last", s_prev.p_last, &n) != ESP_OK) {
        s_prev.p_last[0] = '\0';
    }
    if (nvs_get_u32(s_nvs, "ui_s", &u32v) == ESP_OK) s_prev.ui_s = u32v;
    if (nvs_get_u32(s_nvs, "ui_wall", &u32v) == ESP_OK) s_prev.wall = u32v;
    if (nvs_get_u32(s_nvs, "ui_free", &u32v) == ESP_OK) {
        s_prev.free_last = u32v;
    }
    if (nvs_get_u32(s_nvs, "ui_minf", &u32v) == ESP_OK) {
        s_prev.free_min = u32v;
    }
    if (nvs_get_u32(s_nvs, "pull_s", &u32v) == ESP_OK) s_prev.pull_s = u32v;
    if (nvs_get_u32(s_nvs, "p_start", &u32v) == ESP_OK) {
        s_prev.pull_start_s = u32v;
    }
    if (nvs_get_u32(s_nvs, "f_begin", &u32v) == ESP_OK) {
        s_prev.fetch_begin_s = u32v;
    }
    if (nvs_get_u8(s_nvs, "shtc3", &u8v) == ESP_OK) s_prev.shtc3 = u8v;
    if (nvs_get_u8(s_nvs, "e_s1", &u8v) == ESP_OK) s_prev.pmic_s1 = u8v;
    if (nvs_get_u8(s_nvs, "e_s2", &u8v) == ESP_OK) s_prev.pmic_s2 = u8v;
    n = sizeof(s_prev.pmic_irq);
    nvs_get_blob(s_nvs, "e_irq", s_prev.pmic_irq, &n);
    if (nvs_get_u8(s_nvs, "e_pwrn", &u8v) == ESP_OK) {
        s_prev.pmic_pwron = u8v;
    }
    if (nvs_get_u8(s_nvs, "e_poff", &u8v) == ESP_OK) {
        s_prev.pmic_pwroff = u8v;
    }
    n = sizeof(s_prev.pmic_cfg);
    nvs_get_blob(s_nvs, "e_cfg", s_prev.pmic_cfg, &n);
    for (int i = 0; i < 4; i++) {
        uint32_t c = 0;
        if (nvs_get_u32(s_nvs, s_ff_keys[i], &c) == ESP_OK) s_ff[i] = c;
    }
    uint16_t u16v;
    if (nvs_get_u16(s_nvs, "e_mv", &u16v) == ESP_OK) s_prev.pmic_mv = u16v;
    if (nvs_get_u8(s_nvs, "e_soc", &u8v) == ESP_OK) s_prev.pmic_soc = u8v;
    if (nvs_get_u8(s_nvs, "e_bus", &u8v) == ESP_OK) s_prev.bus = u8v;
    if (nvs_get_u8(s_nvs, "e_busy", &u8v) == ESP_OK) s_prev.busy = u8v;
    n = sizeof(s_prev.rtc);
    nvs_get_blob(s_nvs, "e_rtc", s_prev.rtc, &n);
    s_have_prev = existed;

    /* Push the ended boot into the history ring (ring0 = newest). */
    s_ring_n = 0;
    if (existed) {
        static const char *const ring_keys[4] = {
            "ring0", "ring1", "ring2", "ring3",
        };
        muse_boot_rec_t old[3];
        int old_n = 0;
        for (int i = 0; i < 3; i++) {
            size_t m = sizeof(muse_boot_rec_t);
            if (nvs_get_blob(s_nvs, ring_keys[i], &old[i], &m) == ESP_OK &&
                m == sizeof(muse_boot_rec_t)) {
                old_n = i + 1;
            } else {
                break;
            }
        }
        s_ring[0] = s_prev;
        s_ring_n = 1;
        for (int i = 0; i < old_n && s_ring_n < 4; i++) {
            s_ring[s_ring_n++] = old[i];
        }
        for (int i = 0; i < s_ring_n; i++) {
            nvs_set_blob(s_nvs, ring_keys[i], &s_ring[i],
                         sizeof(muse_boot_rec_t));
        }
    }

    /* Reset the current boot's records, then record its environment. */
    s_stage = MUSE_BOOT_STAGE_STARTED;
    s_wait = MUSE_BOOT_WAIT_NONE;
    s_min_free = UINT32_MAX;
    nvs_set_u8(s_nvs, "stage", s_stage);
    nvs_set_u8(s_nvs, "wait", s_wait);
    nvs_set_i32(s_nvs, "boot_rr", (int32_t)esp_reset_reason());
    nvs_set_str(s_nvs, "fail", "");
    nvs_set_str(s_nvs, "p_last", "");
    nvs_set_u32(s_nvs, "ui_s", 0);
    nvs_set_u32(s_nvs, "ui_wall", 0);
    nvs_set_u32(s_nvs, "ui_free", 0);
    nvs_set_u32(s_nvs, "ui_minf", 0);
    nvs_set_u32(s_nvs, "pull_s", 0);
    nvs_set_u32(s_nvs, "p_start", 0);
    nvs_set_u32(s_nvs, "f_begin", 0);
    nvs_set_u8(s_nvs, "shtc3", 0);
    record_env();
    nvs_commit(s_nvs);
    ESP_LOGI(TAG, "prev boot: rr=%d stage=%d wait=%d fail=%s ui=%u pull=%u "
             "bus=%02x pmic_irq=%02x%02x%02x",
             s_prev.rr, s_prev.stage == 0xFF ? -1 : s_prev.stage,
             s_prev.wait,
             s_prev.fail[0] ? s_prev.fail : "-",
             (unsigned)(s_prev.ui_s == NONE32 ? 0 : s_prev.ui_s),
             (unsigned)(s_prev.pull_s == NONE32 ? 0 : s_prev.pull_s),
             s_env.bus, s_env.pmic_irq[0], s_env.pmic_irq[1],
             s_env.pmic_irq[2]);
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

void muse_boot_diag_wait(uint8_t code)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs || code <= s_wait) {
        return;   /* monotonic, like the stage trail */
    }
    s_wait = code;
    nvs_set_u8(s_nvs, "wait", code);
    nvs_commit(s_nvs);
#endif
}

static void set_outcome(const char *key, const char *code)
{
    if (!s_nvs || !code || !code[0]) {
        return;
    }
    nvs_set_str(s_nvs, key, code);
    nvs_commit(s_nvs);
}

void muse_boot_diag_fail(const char *code)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    set_outcome("fail", code);
    set_outcome("p_last", code);
#endif
}

void muse_boot_diag_pull_result(const char *code)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    set_outcome("p_last", code);
#endif
}

void muse_boot_diag_ui_beat(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    uint32_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_now < s_min_free) {
        s_min_free = free_now;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_ui_beat_us < BEAT_MIN_US) {
        return;
    }
    s_last_ui_beat_us = now;
    time_t wall = time(NULL);
    nvs_set_u32(s_nvs, "ui_s", (uint32_t)(now / 1000000));
    nvs_set_u32(s_nvs, "ui_wall",
                wall > 1700000000 ? (uint32_t)wall : 0);
    nvs_set_u32(s_nvs, "ui_free", free_now);
    nvs_set_u32(s_nvs, "ui_minf",
                s_min_free == UINT32_MAX ? 0 : s_min_free);
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_pull_beat(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_pull_beat_us < BEAT_MIN_US) {
        return;
    }
    s_last_pull_beat_us = now;
    nvs_set_u32(s_nvs, "pull_s", (uint32_t)(now / 1000000));
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_pull_started(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    nvs_set_u32(s_nvs, "p_start",
                (uint32_t)(esp_timer_get_time() / 1000000));
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_fetch_begin(void)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    nvs_set_u32(s_nvs, "f_begin",
                (uint32_t)(esp_timer_get_time() / 1000000));
    nvs_commit(s_nvs);
    muse_boot_diag_stage(MUSE_BOOT_STAGE_FETCH_STARTED);
#endif
}

void muse_boot_diag_note_shtc3(bool ok)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs || s_shtc3_noted) {
        return;
    }
    s_shtc3_noted = true;
    nvs_set_u8(s_nvs, "shtc3", ok ? 1 : 2);
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_note_full_refresh(bool strip, bool paused)
{
#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
    if (!s_nvs) {
        return;
    }
    int idx = (strip ? 2 : 0) + (paused ? 1 : 0);
    s_ff[idx]++;
    nvs_set_u32(s_nvs, s_ff_keys[idx], s_ff[idx]);
    nvs_commit(s_nvs);
#endif
}

void muse_boot_diag_full_refresh_counts(uint32_t *frame_awake,
                                        uint32_t *frame_paused,
                                        uint32_t *strip_awake,
                                        uint32_t *strip_paused)
{
    if (frame_awake) *frame_awake = s_ff[0];
    if (frame_paused) *frame_paused = s_ff[1];
    if (strip_awake) *strip_awake = s_ff[2];
    if (strip_paused) *strip_paused = s_ff[3];
}

int muse_boot_diag_prev_reset_reason(void)
{
    return s_have_prev ? s_prev.rr : -1;
}

int muse_boot_diag_prev_stage(void)
{
    return s_have_prev && s_prev.stage != 0xFF ? s_prev.stage : -1;
}

int muse_boot_diag_prev_wait(void)
{
    return s_have_prev ? s_prev.wait : -1;
}

const char *muse_boot_diag_prev_fail(void)
{
    return s_have_prev && s_prev.fail[0] ? s_prev.fail : NULL;
}

const muse_boot_rec_t *muse_boot_diag_prev(void)
{
    return &s_prev;
}

const muse_boot_rec_t *muse_boot_diag_env(void)
{
    return &s_env;
}

const muse_boot_rec_t *muse_boot_diag_history(int idx)
{
    return idx >= 0 && idx < s_ring_n ? &s_ring[idx] : NULL;
}
