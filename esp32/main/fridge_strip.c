/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// The gadget-owned sidebar (stage 3, see fridge_strip.h): a task that
// keeps the band's content current — the clock from the onboard
// PCF85063 RTC (seeded at boot, disciplined by SNTP), kitchen
// temperature and humidity from the onboard SHTC3, the link state,
// the manifest's data age, and the battery when one is fitted — and
// hands each changed band to the e-ink UI, which window-updates it
// onto the panel. Everything is read and decided on the gadget; no
// sensor reading leaves the device. The pure logic (register images,
// decodes, the staleness judgement, the band composer) lives in
// fridge_strip_logic.c; this file is the touching.

#include "fridge_strip.h"

#include "sdkconfig.h"

#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config_store.h"
#include "fridge_strip_logic.h"
#include "muse_boot_diag.h"
#include "muse_ui.h"
#include "noise_control.h"
// The shared I2C bus helpers the board file itself uses (the bus is
// owned by FreeInk's TwoWire shim; each call is one whole transaction).
#include "../components/muse/boards/waveshare_s3_epaper_397_i2c.h"

static const char *TAG = "link.fridge.strip";

// ---- Manifest state (written by fridge_pull) --------------------------

static _Atomic int64_t s_generated_at;
static _Atomic bool s_manifest_noted;

void fridge_strip_note_manifest(int64_t generated_at) {
    if (generated_at <= 0) return;
    atomic_store(&s_generated_at, generated_at);
    atomic_store(&s_manifest_noted, true);
}

int64_t fridge_strip_generated_at(void) {
    return atomic_load(&s_generated_at);
}

bool fridge_strip_manifest_noted(void) {
    return atomic_load(&s_manifest_noted);
}

// ---- Onboard devices ----------------------------------------------------

#define PCF85063_ADDR 0x51
#define PCF85063_REG_TIME 0x04
#define SHTC3_ADDR 0x70
#define AXP_ADDR 0x34
#define AXP_REG_STATUS2 0x01  // [7:5] charge state, 001 = charging
#define AXP_REG_BAT_PCT 0xA4
#define AXP_REG_VBAT_H 0x34

static bool rtc_read(fridge_rtc_time_t *out) {
    uint8_t reg = PCF85063_REG_TIME;
    uint8_t raw[7];
    if (!ws397_i2c_transmit_receive(PCF85063_ADDR, &reg, 1, raw, 7)) {
        return false;
    }
    return fridge_rtc_unpack(raw, out);
}

static bool rtc_write(const fridge_rtc_time_t *t) {
    uint8_t buf[8];
    buf[0] = PCF85063_REG_TIME;
    if (!fridge_rtc_pack(t, buf + 1)) return false;
    return ws397_i2c_transmit(PCF85063_ADDR, buf, sizeof(buf));
}

static void rtc_time_to_tm(const fridge_rtc_time_t *t, struct tm *tm) {
    memset(tm, 0, sizeof(*tm));
    tm->tm_year = (int)t->year - 1900;
    tm->tm_mon = (int)t->month - 1;
    tm->tm_mday = (int)t->day;
    tm->tm_hour = (int)t->hour;
    tm->tm_min = (int)t->minute;
    tm->tm_sec = (int)t->second;
    tm->tm_wday = (int)t->weekday;
    tm->tm_isdst = -1;
}

static void tm_to_rtc_time(const struct tm *tm, fridge_rtc_time_t *t) {
    t->year = (unsigned)(tm->tm_year + 1900);
    t->month = (unsigned)(tm->tm_mon + 1);
    t->day = (unsigned)tm->tm_mday;
    t->hour = (unsigned)tm->tm_hour;
    t->minute = (unsigned)tm->tm_min;
    t->second = (unsigned)tm->tm_sec;
    t->weekday = (unsigned)tm->tm_wday;
}

// One SHTC3 measurement: wake, measure (temperature first), read,
// sleep — the sequence waveshare_154g_shtc3.c uses on the same sensor.
static bool shtc3_read(float *temp_c, float *rh_pct) {
    static const uint8_t wakeup[2] = {0x35, 0x17};
    static const uint8_t measure[2] = {0x78, 0x66};
    static const uint8_t sleep_cmd[2] = {0xB0, 0x98};
    uint8_t raw[6];
    if (!ws397_i2c_transmit(SHTC3_ADDR, wakeup, 2)) return false;
    vTaskDelay(pdMS_TO_TICKS(1));
    if (!ws397_i2c_transmit(SHTC3_ADDR, measure, 2)) return false;
    vTaskDelay(pdMS_TO_TICKS(13));
    bool ok = ws397_i2c_receive(SHTC3_ADDR, raw, 6);
    ws397_i2c_transmit(SHTC3_ADDR, sleep_cmd, 2);
    return ok && fridge_shtc3_decode(raw, temp_c, rh_pct);
}

// The board file's own battery reading (board_waveshare_s3_epaper_397.c
// read_power): SoC from 0xA4, VBAT as 13-bit millivolts over 0x34/0x35,
// charge state from STATUS2 [7:5] (001 = charging, stage 3.14).
// A battery counts as fitted only when both readings are in range —
// with none fitted the gauge reports neither.
static bool battery_read(int *soc_out, bool *charging_out) {
    uint8_t reg, soc, hi, lo, status2;
    reg = AXP_REG_BAT_PCT;
    if (!ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, &soc, 1)) return false;
    reg = AXP_REG_VBAT_H;
    if (!ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, &hi, 1)) return false;
    reg = (uint8_t)(AXP_REG_VBAT_H + 1);
    if (!ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, &lo, 1)) return false;
    reg = AXP_REG_STATUS2;
    if (!ws397_i2c_transmit_receive(AXP_ADDR, &reg, 1, &status2, 1)) {
        return false;
    }
    unsigned mv = ((unsigned)(hi & 0x1F) << 8) | lo;
    if (soc > 100 || mv < 2500 || mv > 5000) return false;
    *soc_out = soc;
    *charging_out = ((status2 >> 5) & 0x07) == 0x01;
    return true;
}

// ---- The sidebar task -----------------------------------------------------

#define STRIP_POLL_MS 5000
#define STRIP_SENSOR_US (10LL * 60 * 1000000)   // SHTC3 + battery cadence
#define STRIP_RTC_CHECK_US (3600LL * 1000000)   // RTC discipline cadence
#define LOW_BATT_PCT 20

static uint8_t s_band[FRIDGE_STRIP_BAND_ROWS][FRIDGE_STRIP_BAND_ROW_BYTES];

static void fridge_strip_task(void *arg) {
    (void)arg;
    // The band shows local time: America/Toronto (EST/EDT, North
    // American rules) — the household's timezone.
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();

    bool synced = false;  // the clock holds a trusted time
    // Seed from the RTC: after a power cut with a battery fitted the
    // RTC kept time while the gadget was off. Without a battery it
    // stopped too — its stop flag says so, and the clock waits for
    // SNTP rather than showing a wrong time.
    fridge_rtc_time_t rtc;
    if (rtc_read(&rtc)) {
        struct tm tm;
        rtc_time_to_tm(&rtc, &tm);
        time_t epoch = mktime(&tm);
        if (epoch > 0) {
            struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
            settimeofday(&tv, NULL);
            synced = true;
            ESP_LOGI(TAG, "clock seeded from RTC: %04u-%02u-%02u %02u:%02u",
                     rtc.year, rtc.month, rtc.day, rtc.hour, rtc.minute);
        }
    }

    bool sntp_started = false;
    bool sntp_synced = false;
    bool sensors_valid = false;
    float temp_c = 0, rh_pct = 0;
    bool batt_present = false;
    bool batt_charging = false;
    int batt_soc = 100;
    int64_t next_sensor_us = 0;  // read on the first pass
    int64_t next_rtc_check_us = esp_timer_get_time() + STRIP_RTC_CHECK_US;

    for (;;) {
        int64_t now_us = esp_timer_get_time();

        if (!sntp_started && config_setup_complete()) {
            esp_sntp_config_t cfg =
                ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            if (esp_netif_sntp_init(&cfg) == ESP_OK) {
                sntp_started = true;
            }
        }
        if (sntp_started && !sntp_synced
            && esp_netif_sntp_sync_wait(pdMS_TO_TICKS(100)) == ESP_OK) {
            sntp_synced = true;
            synced = true;
            ESP_LOGI(TAG, "clock synced by SNTP");
        }

        if (now_us >= next_sensor_us) {
            next_sensor_us = now_us + STRIP_SENSOR_US;
            float t, rh;
            bool s_ok = shtc3_read(&t, &rh);
            /* Stage 3.22: the boot forensics keep the first read's
             * outcome (only the first call records; see
             * muse_boot_diag.h). */
            muse_boot_diag_note_shtc3(s_ok);
            if (s_ok) {
                temp_c = t;
                rh_pct = rh;
                sensors_valid = true;
            }
            int soc;
            bool charging;
            batt_present = battery_read(&soc, &charging);
            if (batt_present) {
                batt_soc = soc;
                batt_charging = charging;
            }
        }

        // Keep the RTC honest from the SNTP-disciplined clock, so the
        // next boot seeds a good time even after a long power cut.
        if (sntp_synced && now_us >= next_rtc_check_us) {
            next_rtc_check_us = now_us + STRIP_RTC_CHECK_US;
            time_t now_s = time(NULL);
            struct tm tm;
            localtime_r(&now_s, &tm);
            fridge_rtc_time_t want, have;
            tm_to_rtc_time(&tm, &want);
            if (!rtc_read(&have) || have.year != want.year
                || have.month != want.month || have.day != want.day
                || have.hour != want.hour
                || (have.minute > want.minute
                        ? have.minute - want.minute
                        : want.minute - have.minute) > 1) {
                rtc_write(&want);
            }
        }

        // Compose the band from whatever is currently known. The UI
        // seam ignores a band identical to the one it last applied,
        // so composing on every pass costs nothing when nothing moved.
        time_t now_s = time(NULL);
        struct tm tm;
        localtime_r(&now_s, &tm);
        char clock_text[6], date_text[10], sensors_text[16];
        fridge_strip_format_clock(clock_text, synced, (unsigned)tm.tm_hour,
                                  (unsigned)tm.tm_min);
        fridge_strip_format_date(date_text, (unsigned)(tm.tm_mon + 1),
                                 (unsigned)tm.tm_mday,
                                 (unsigned)tm.tm_wday);
        fridge_strip_format_sensors(sensors_text, sensors_valid, temp_c,
                                    rh_pct);
        unsigned icons = 0;
        bool connected = config_setup_complete()
                         && noise_ctrl_is_connected();
        if (!connected) icons |= FRIDGE_STRIP_ICON_DISCONNECT;
        if (synced && fridge_data_stale(fridge_strip_manifest_noted(),
                                         fridge_strip_generated_at(),
                                         (int64_t)now_s)) {
            icons |= FRIDGE_STRIP_ICON_STALE;
        }
        if (batt_present && batt_soc < LOW_BATT_PCT) {
            icons |= FRIDGE_STRIP_ICON_LOWBATT;
        }
        // Charging (stage 3.14): the icon plus the charge level,
        // only while the PMIC reports charging; the composer
        // suppresses the low-battery icon in that state.
        char batt_text[5];
        const char *batt_seg = NULL;
        if (batt_present && batt_charging) {
            icons |= FRIDGE_STRIP_ICON_CHARGING;
            fridge_strip_format_batt(batt_text, (unsigned)batt_soc);
            batt_seg = batt_text;
        }
        fridge_strip_content_t content = {
            .clock = clock_text,
            .sensors = sensors_valid ? sensors_text : NULL,
            .date = synced ? date_text : NULL,
            .batt = batt_seg,
            .icons = icons,
        };
        fridge_strip_compose(&content, s_band);
        muse_eink_strip_update(&s_band[0][0]);

        vTaskDelay(pdMS_TO_TICKS(STRIP_POLL_MS));
    }
}

bool fridge_strip_start(void) {
    static bool started = false;
    if (started) return true;
    // Stage 3.5 tried this task's stack in PSRAM
    // (xTaskCreateWithCaps): the device then reboot-looped — first
    // frame at ~15 s, sidebar start, crash, repeat (health uptime
    // never passed ~30 s). 3.6 restores the internal stack and keeps
    // only the deferred start (see fridge_pull.c), bisecting the
    // loop: if it is gone, the PSRAM stack was the cause; the stack
    // lands after the first frame now, when the boot heap no longer
    // decides the fetch gate.
    if (xTaskCreate(fridge_strip_task, "fridge_strip", 6144, NULL, 3,
                    NULL)
        != pdPASS) {
        ESP_LOGW(TAG, "sidebar task failed to start");
        return false;
    }
    started = true;
    return true;
}

#endif  // CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
