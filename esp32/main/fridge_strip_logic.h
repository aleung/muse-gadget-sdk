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

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pure logic for the gadget-owned sidebar (stage 3): the PCF85063 RTC
// register image, the SHTC3 measurement decode, the data-staleness
// judgement, the sidebar's text segments, and the composer that turns
// them into the panel band bitmap. No IDF, no allocation, no I/O —
// fridge_strip.c does the touching; this file is what the host tests
// drive.

// ---- PCF85063 RTC (I2C 0x51), time registers 0x04..0x0A -------------

typedef struct {
    unsigned second, minute, hour;  // 0-59, 0-59, 0-23
    unsigned day, month, year;      // 1-31, 1-12, full year 2000-2099
    unsigned weekday;               // 0 = Sunday .. 6 = Saturday
} fridge_rtc_time_t;

// Packs `t` into the 7 register bytes (seconds first). The oscillator
// stop flag is written clear: a pack is a fresh, trusted time. Fails
// on any field out of range.
bool fridge_rtc_pack(const fridge_rtc_time_t *t, uint8_t out[7]);

// Unpacks the 7 register bytes. Fails when the oscillator stop flag
// is set (the RTC lost power and its time is meaningless) or any
// field is not valid BCD in range.
bool fridge_rtc_unpack(const uint8_t in[7], fridge_rtc_time_t *t);

// ---- SHTC3 temperature / humidity (I2C 0x70) -------------------------

// Decodes one 6-byte measurement (temperature word + CRC, humidity
// word + CRC) into degrees Celsius and percent RH. False on a CRC
// mismatch. The conversion is Sensirion's datasheet formula, as in
// waveshare_154g_shtc3.c.
bool fridge_shtc3_decode(const uint8_t raw[6], float *temp_c, float *rh_pct);

// ---- Data staleness ---------------------------------------------------

// The gadget judges the server's data, not the other way round: the
// manifest's generated_at against the gadget's own clock. The render
// pipeline runs every 8 h, so healthy data is never 12 h old; a dead
// pipeline crosses the threshold within 4 h of its first missed run.
#define FRIDGE_STALE_AFTER_SEC (12 * 3600)

bool fridge_data_stale(bool manifest_loaded, int64_t generated_at,
                       int64_t now_epoch);

// ---- Sidebar text segments ---------------------------------------------

// "HH:MM" once the clock has been synced from a manifest, "--:--"
// before that. out holds 5 chars + NUL.
void fridge_strip_format_clock(char out[6], bool synced, unsigned hour,
                               unsigned minute);

// "MM-DD Www" (weekday 0 = Sunday, English abbreviations, like the
// renderer's strip). out holds 9 chars + NUL.
void fridge_strip_format_date(char out[10], unsigned month, unsigned day,
                              unsigned weekday);

// "23.5°C 48%": one decimal of temperature, whole percent humidity.
// The degree sign is not ASCII; it is written as FRIDGE_STRIP_DEGREE
// and the composer draws it as a small ring. A missing reading blanks
// the segment (the caller passes valid=false and shows nothing).
#define FRIDGE_STRIP_DEGREE '\x01'
void fridge_strip_format_sensors(char out[16], bool valid, float temp_c,
                                 float rh_pct);

// ---- The band bitmap -----------------------------------------------------

#define FRIDGE_STRIP_ICON_DISCONNECT (1u << 0)  // session down
#define FRIDGE_STRIP_ICON_STALE      (1u << 1)  // data older than 12 h
#define FRIDGE_STRIP_ICON_LOWBATT    (1u << 2)  // battery under threshold
#define FRIDGE_STRIP_ICON_CHARGING   (1u << 3)  // battery on charge

// "78%": the battery's charge level while charging, drawn right
// after the charging icon (stage 3.14, user 2026-12-01). pct is
// clamped to 100. out holds 4 chars + NUL.
void fridge_strip_format_batt(char out[5], unsigned pct);

typedef struct {
    const char *clock;    // fridge_strip_format_clock output, NULL = blank
    const char *sensors;  // fridge_strip_format_sensors output, NULL = blank
    const char *date;     // fridge_strip_format_date output, NULL = blank
    const char *batt;     // fridge_strip_format_batt output, drawn after
                          // the charging icon; NULL = icon without text
    unsigned icons;       // FRIDGE_STRIP_ICON_* bitmask. Display policy
                          // (in the composer): faults first — disconnect,
                          // stale, low battery — then charging; at most
                          // three show; charging suppresses low battery.
} fridge_strip_content_t;

// The sidebar band: a 40 px wide, 480 row bitmap the e-ink seam
// writes at framebuffer x in [760, 800) of the 800x480 landscape
// frame (the edge the server renderer's strip occupies in the
// panel's working orientation), 1 = white and 0 = black with the
// MSB the leftmost pixel — the FreeInk framebuffer's convention.
// Inside the band, content occupies x in [7, 37) with the separator
// at x = 1; the composer emits the band pre-rotated so the text
// reads correctly once placed.
#define FRIDGE_STRIP_BAND_ROW_BYTES 5
#define FRIDGE_STRIP_BAND_ROWS 480

void fridge_strip_compose(
    const fridge_strip_content_t *content,
    uint8_t band[FRIDGE_STRIP_BAND_ROWS][FRIDGE_STRIP_BAND_ROW_BYTES]);

#ifdef __cplusplus
}
#endif
