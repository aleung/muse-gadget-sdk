/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Waveshare ESP32-S3-ePaper-3.97: ESP32-S3-WROOM-1-N16R8, 16 MB flash,
 * 8 MB octal PSRAM, SSD1677 800x480 e-paper, AXP2101 PMIC, four buttons
 * and no touch panel. FreeInk drives the panel (its "ws397" profile) and
 * Muse's e-ink layer draws on it (eink/).
 *
 * Hardware reference: waveshareteam/ESP32-S3-ePaper-3.97 vendor sources
 * via FreeInk's profile and bring-up notes (freeink-sdk
 * docs/waveshare-epaper-397-support.md, libs/hardware/BoardConfig
 * WS_EPAPER_397, libs/hardware/BoardConfig/include/Axp2101.h):
 *   EPD SPI SCK 11, MOSI 12, CS 10, DC 9, RST 46, BUSY 3 — owned by
 *   FreeInk's profile, not repeated here;
 *   the EPD power rail (EPD_VCC) is the main 3V3 rail through a Q2
 *   load switch whose control the AXP2101's ALDO3 drives (PMIC at
 *   I2C 0x34 on SDA 41 / SCL 42), switched by FreeInk's EpdBus
 *   through the TwoWire shim (board_waveshare_s3_epaper_397_wire.cpp);
 *   this file uses the same bus for the PMIC's gauge and power-off;
 *   buttons UP 4, OK 5, DOWN 6, BOOT 0, all active-low.
 *
 * v1 is display-only: the ES8311 codec and the board's microphone are not
 * wired up (no audio_init / mic_init), so replies are read on screen.
 * Orientation, the reused Sticky grayscale LUT and the PMIC behaviour
 * below are NOT yet verified on this hardware — see the build log.
 */
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_board.h"
#include "eink/muse_eink.h"
#include "waveshare_s3_epaper_397_i2c.h"

#define SCREEN_W 800
#define SCREEN_H 480

static const char *TAG = "ws397";
static muse_gpio_button_t s_up, s_ok, s_down, s_boot;

/* AXP2101 registers (datasheet via FreeInk's Axp2101.h). */
#define AXP_ADDR            0x34
#define AXP_REG_STATUS1     0x00   /* [5] VBUS good */
#define AXP_REG_STATUS2     0x01   /* [7:5] charge state, 001 = charging */
#define AXP_REG_COMMON_CFG  0x10   /* [0] soft power-off */
#define AXP_REG_ADC_CTRL    0x30   /* [0] VBAT ADC enable */
#define AXP_REG_VBAT_H      0x34   /* 13-bit VBAT in mV over 0x34/0x35 */
#define AXP_REG_GAUGE_CTRL  0xA2   /* [0] fuel gauge enable */
#define AXP_REG_BAT_PCT     0xA4   /* SoC, whole percent */

uint8_t ws397_bus_pre_recovery = 0xFF;

/* Stage 3.23: free a bus a slave was left holding by a power event,
 * before the I2C driver exists. The power-loss hang's leading
 * suspect is state inherited across a partial power cut: the SoC
 * rail dropped while a bus slave (the RTC has its own backup
 * domain) kept mid-transaction state and SDA low. 3.22 could only
 * sample the levels at muse_boot_diag_early() — by then this file's
 * axp_ensure() had already created the driver, and bit-banging
 * against a live driver is worse than useless — so the recovery
 * moves here, to the one place earlier than the driver: the top of
 * init(). If SDA reads low, clock SCL nine times with SDA released
 * (a slave mid-byte clocks its remaining bits out and lets go),
 * then issue a STOP. The outcome byte (see the i2c header) is read
 * by muse_boot_diag_early() later in the same boot. The I2C driver
 * reconfigures both pins when it creates the bus, so the GPIO
 * configuration left behind here costs nothing. */
static void i2c_bus_pre_recovery(void)
{
    uint8_t bits = 0;
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << GPIO_NUM_41) | (1ULL << GPIO_NUM_42),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) {
        ws397_bus_pre_recovery = bits;
        return;
    }
    gpio_set_level(GPIO_NUM_42, 1);   /* SCL released */
    gpio_set_level(GPIO_NUM_41, 1);   /* SDA released */
    esp_rom_delay_us(50);
    if (gpio_get_level(GPIO_NUM_41) == 0) {
        bits |= 0x01;                 /* SDA held low */
        bits |= 0x02;                 /* recovery attempted */
        for (int i = 0; i < 9; i++) {
            gpio_set_level(GPIO_NUM_42, 0);
            esp_rom_delay_us(10);
            gpio_set_level(GPIO_NUM_42, 1);
            esp_rom_delay_us(10);
        }
        /* STOP: SDA low, then high, while SCL stays high. */
        gpio_set_level(GPIO_NUM_41, 0);
        esp_rom_delay_us(10);
        gpio_set_level(GPIO_NUM_41, 1);
        esp_rom_delay_us(10);
        if (gpio_get_level(GPIO_NUM_41)) {
            bits |= 0x04;             /* SDA high again */
        }
        ESP_LOGW(TAG, "I2C bus stuck at boot (SDA low); 9-clock "
                 "recovery %s", bits & 0x04 ? "freed SDA" : "FAILED");
    }
    ws397_bus_pre_recovery = bits;
}

static bool axp_read(uint8_t reg, uint8_t *value)
{
    return ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, value, 1);
}

static bool axp_update(uint8_t reg, uint8_t clear_mask, uint8_t set_mask)
{
    uint8_t value;
    if (!axp_read(reg, &value)) return false;
    uint8_t updated = (uint8_t)((value & ~clear_mask) | set_mask);
    if (updated == value) return true;
    const uint8_t w[2] = {reg, updated};
    return ws397_i2c_transmit(AXP_ADDR, w, sizeof(w));
}

/* The same one-time setup FreeInk's axp2101::ensureBooted() does (VBAT ADC
 * and fuel gauge on); ALDO3's voltage/enable belong to FreeInk's EpdBus. */
static bool axp_ensure(void)
{
    static bool tried;
    static bool ok;
    if (tried) return ok;
    tried = true;
    ok = axp_update(AXP_REG_ADC_CTRL, 0, 0x01) &&
         axp_update(AXP_REG_GAUGE_CTRL, 0, 0x01);
    if (!ok) ESP_LOGW(TAG, "AXP2101 not answering on I2C (SDA=41 SCL=42); battery and panel rail unavailable");
    return ok;
}

static esp_err_t init(void)
{
    i2c_bus_pre_recovery();   /* before axp_ensure() creates the driver */
    (void)axp_ensure();
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_up, GPIO_NUM_4), TAG, "UP button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_ok, GPIO_NUM_5), TAG, "OK button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_down, GPIO_NUM_6), TAG, "DOWN button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "BOOT button");
    return ESP_OK;
}

/* No touch panel on this board; the e-ink UI still requires the hook. */
static bool touch_read(int16_t *x, int16_t *y)
{
    (void)x;
    (void)y;
    return false;
}

static unsigned poll_buttons(void)
{
    unsigned out = 0;
    unsigned up = muse_gpio_button_poll(&s_up);
    unsigned ok = muse_gpio_button_poll(&s_ok);
    unsigned down = muse_gpio_button_poll(&s_down);
    unsigned boot = muse_gpio_button_poll(&s_boot);
    if (up & MUSE_BTN_TALK_PRESS) out |= MUSE_BTN_UP;
    if (down & MUSE_BTN_TALK_PRESS) out |= MUSE_BTN_DOWN;
    /* OK is the talk key (pairing confirm, push-to-talk) and Enter. */
    if (ok & MUSE_BTN_TALK_PRESS) out |= MUSE_BTN_TALK_PRESS | MUSE_BTN_ENTER;
    if (ok & MUSE_BTN_TALK_RELEASE) out |= MUSE_BTN_TALK_RELEASE;
    /* BOOT is Back, as in the vendor/FreeInk profile; Home Link also reads
     * GPIO0 itself for its setup gestures (see the overlay). */
    if (boot & MUSE_BTN_TALK_PRESS) out |= MUSE_BTN_ESCAPE | MUSE_BTN_AUX_PRESS;
    if (boot & MUSE_BTN_TALK_RELEASE) out |= MUSE_BTN_AUX_RELEASE;
    return out;
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_button_t *const lines[] = {&s_up, &s_ok, &s_down, &s_boot};
    muse_gpio_buttons_wait(lines, 4, timeout_ms);
}

static esp_err_t read_power(muse_power_t *out)
{
    out->usb = false;
    out->battery_pct = -1;
    out->battery_mv = 0;
    out->charging = false;
    if (!axp_ensure()) return ESP_OK;
    uint8_t status1, status2, soc, hi, lo;
    if (!axp_read(AXP_REG_STATUS1, &status1) || !axp_read(AXP_REG_STATUS2, &status2) ||
        !axp_read(AXP_REG_BAT_PCT, &soc) || !axp_read(AXP_REG_VBAT_H, &hi) ||
        !axp_read((uint8_t)(AXP_REG_VBAT_H + 1), &lo)) return ESP_OK;
    out->usb = status1 & (1 << 5);
    out->charging = ((status2 >> 5) & 0x07) == 0x01;
    if (soc <= 100) out->battery_pct = soc;
    uint16_t mv = (uint16_t)(((hi & 0x1F) << 8) | lo);
    if (mv >= 2500 && mv <= 5000) out->battery_mv = mv;
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    /* COMMON_CONFIG[0] is the PMIC's soft power-off: every rail drops.
     * A PWRKEY press (or USB) boots the board again. */
    if (!axp_update(AXP_REG_COMMON_CFG, 0, 0x01)) return ESP_ERR_NOT_SUPPORTED;
    vTaskDelay(pdMS_TO_TICKS(500));
    return ESP_FAIL;   /* power should already be gone */
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-ePaper-3.97",
    .width = SCREEN_W,
    .height = SCREEN_H,
    .epaper = true,
    .touch = false,
    .keyboard = true,
    .diagonal_in = 3.97f,
    .talk_button = "OK key",
    .aux_button = "BOOT",
    .frame_ms = 250,   /* as the Sticky; presentation still waits for BUSY */
    .init = init,
    .display_pause = muse_eink_display_pause,
    .touch_read = touch_read,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = read_power,
    .power_off = power_off,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
