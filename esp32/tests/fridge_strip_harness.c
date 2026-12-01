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

// Drives fridge_strip_logic.c: the PCF85063 register image, the SHTC3
// decode, the staleness judgement, the segment formatters, and the
// band composer (geometry and orientation, not pixel-perfect art).

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fridge_strip_logic.h"

static int s_checks;

#define CHECK(cond)                                                     \
    do {                                                                \
        s_checks++;                                                     \
        if (!(cond)) {                                                  \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                    __LINE__, #cond);                                   \
            exit(1);                                                    \
        }                                                               \
    } while (0)

static void test_rtc(void) {
    fridge_rtc_time_t t = {.second = 5, .minute = 7, .hour = 13,
                           .day = 18, .month = 11, .year = 2026,
                           .weekday = 3};
    uint8_t regs[7];
    CHECK(fridge_rtc_pack(&t, regs));
    CHECK(regs[0] == 0x05 && regs[1] == 0x07 && regs[2] == 0x13);
    CHECK(regs[3] == 0x18 && regs[4] == 0x03 && regs[5] == 0x11);
    CHECK(regs[6] == 0x26);
    fridge_rtc_time_t back;
    CHECK(fridge_rtc_unpack(regs, &back));
    CHECK(back.second == 5 && back.minute == 7 && back.hour == 13);
    CHECK(back.day == 18 && back.month == 11 && back.year == 2026);
    CHECK(back.weekday == 3);

    // OSF set: the RTC lost power; the time must be refused.
    regs[0] |= 0x80;
    CHECK(!fridge_rtc_unpack(regs, &back));
    regs[0] &= 0x7F;

    // Bad BCD and out-of-range fields are refused both ways.
    regs[1] = 0x7A;
    CHECK(!fridge_rtc_unpack(regs, &back));
    regs[1] = 0x07;
    regs[5] = 0x13;  // month 13
    CHECK(!fridge_rtc_unpack(regs, &back));
    regs[5] = 0x11;
    fridge_rtc_time_t bad = t;
    bad.hour = 24;
    CHECK(!fridge_rtc_pack(&bad, regs));
    bad = t;
    bad.year = 1999;
    CHECK(!fridge_rtc_pack(&bad, regs));
    bad = t;
    bad.weekday = 7;
    CHECK(!fridge_rtc_pack(&bad, regs));
    CHECK(!fridge_rtc_pack(NULL, regs));
    CHECK(!fridge_rtc_unpack(NULL, &back));
}

static void test_shtc3(void) {
    float temp = 0, rh = 0;
    // 25.0 C / 50 %RH (CRC-8 poly 0x31 init 0xFF, computed by hand).
    const uint8_t v1[6] = {0x66, 0x66, 0x93, 0x80, 0x00, 0xA2};
    CHECK(fridge_shtc3_decode(v1, &temp, &rh));
    CHECK(temp > 24.9f && temp < 25.1f);
    CHECK(rh > 49.9f && rh < 50.1f);
    // Range ends: -45 C and 100 %RH are representable.
    const uint8_t v2[6] = {0x00, 0x00, 0x81, 0xFF, 0xFF, 0xAC};
    CHECK(fridge_shtc3_decode(v2, &temp, &rh));
    CHECK(temp > -45.1f && temp < -44.9f);
    CHECK(rh > 99.9f && rh < 100.1f);
    // A flipped CRC byte fails.
    uint8_t v3[6];
    memcpy(v3, v1, 6);
    v3[2] ^= 0x01;
    CHECK(!fridge_shtc3_decode(v3, &temp, &rh));
    memcpy(v3, v1, 6);
    v3[5] ^= 0x80;
    CHECK(!fridge_shtc3_decode(v3, &temp, &rh));
    CHECK(!fridge_shtc3_decode(NULL, &temp, &rh));
}

static void test_stale(void) {
    const int64_t gen = 1795025853LL;
    CHECK(!fridge_data_stale(true, gen, gen + 3600));
    CHECK(!fridge_data_stale(true, gen, gen + FRIDGE_STALE_AFTER_SEC));
    CHECK(fridge_data_stale(true, gen, gen + FRIDGE_STALE_AFTER_SEC + 1));
    CHECK(!fridge_data_stale(false, gen, gen + 100 * 3600));
    CHECK(!fridge_data_stale(true, 0, gen + 100 * 3600));
    CHECK(!fridge_data_stale(true, gen, gen - 60));  // clock behind data
}

static void test_format(void) {
    char buf[16];
    fridge_strip_format_clock(buf, true, 13, 45);
    CHECK(strcmp(buf, "13:45") == 0);
    fridge_strip_format_clock(buf, true, 0, 5);
    CHECK(strcmp(buf, "00:05") == 0);
    fridge_strip_format_clock(buf, false, 13, 45);
    CHECK(strcmp(buf, "--:--") == 0);

    fridge_strip_format_date(buf, 11, 18, 3);  // 2026-11-18 is a Wednesday
    CHECK(strcmp(buf, "11-18 Wed") == 0);
    fridge_strip_format_date(buf, 1, 2, 0);
    CHECK(strcmp(buf, "01-02 Sun") == 0);

    fridge_strip_format_sensors(buf, true, 23.54f, 47.6f);
    CHECK(strcmp(buf, "23.5\x01" " 48%") == 0);
    fridge_strip_format_sensors(buf, true, 23.55f, 47.4f);
    CHECK(strcmp(buf, "23.6\x01" " 47%") == 0);
    fridge_strip_format_sensors(buf, true, -3.5f, 100.0f);
    CHECK(strcmp(buf, "-3.5\x01" " 100%") == 0);
    fridge_strip_format_sensors(buf, true, 0.04f, 0.0f);
    CHECK(strcmp(buf, "0.0\x01" " 0%") == 0);
    fridge_strip_format_sensors(buf, false, 23.5f, 48.0f);
    CHECK(buf[0] == '\0');

    fridge_strip_format_batt(buf, 0);
    CHECK(strcmp(buf, "0%") == 0);
    fridge_strip_format_batt(buf, 5);
    CHECK(strcmp(buf, "5%") == 0);
    fridge_strip_format_batt(buf, 78);
    CHECK(strcmp(buf, "78%") == 0);
    fridge_strip_format_batt(buf, 100);
    CHECK(strcmp(buf, "100%") == 0);
    fridge_strip_format_batt(buf, 140);  // clamped
    CHECK(strcmp(buf, "100%") == 0);
}

// Counts black pixels in the band, optionally restricted to a
// framebuffer y range [y0, y1).
static unsigned band_ink(const uint8_t band[480][5], int y0, int y1) {
    unsigned n = 0;
    for (int y = y0; y < y1; y++) {
        for (int b = 0; b < 5; b++) {
            uint8_t v = (uint8_t)~band[y][b];
            while (v) {
                n += v & 1;
                v >>= 1;
            }
        }
    }
    return n;
}

static void test_compose(void) {
    static uint8_t band[480][5];
    fridge_strip_content_t empty = {0};
    fridge_strip_compose(&empty, band);
    // No content: everything white except the separator column
    // (band x = 1 -> byte 0, bit 0x40) on rows 8..471.
    CHECK(band[0][0] == 0xFF && band[479][0] == 0xFF);
    CHECK(band[100][0] == (0xFF & ~0x40));
    CHECK(band_ink(band, 0, 480) == 464);

    // Layout (2026-11-18): date+time grouped at the canvas start,
    // which the rotation maps to the START of the band (band row =
    // canvas x); the sensors slot lands at the END of the band.
    // (Separator ink inside a y range [y0, y1) is min(y1,472)-max(y0,8)
    // bits when positive: 72 for both ranges used below.)
    fridge_strip_content_t clock_only = {.clock = "13:45"};
    fridge_strip_compose(&clock_only, band);
    CHECK(band_ink(band, 0, 80) > 72 + 100);
    CHECK(band_ink(band, 400, 480) == 72);
    fridge_strip_content_t date_only = {.date = "11-18 Wed"};
    fridge_strip_compose(&date_only, band);
    CHECK(band_ink(band, 0, 80) > 100);
    CHECK(band_ink(band, 400, 480) == 72);

    // Ink never escapes the band's content zone (band x 7..36 plus
    // the separator at x = 1): byte 0 holds x 0..7, where only x = 1
    // (bit 0x40, the separator) and x = 7 (bit 0x01) may be ink;
    // byte 4 holds x 32..39, where only x 32..36 (bits 0x80..0x08)
    // may be ink.
    fridge_strip_content_t full = {.clock = "13:45",
                                   .sensors = "23.5\x01" " 48%",
                                   .date = "11-18 Wed",
                                   .icons = FRIDGE_STRIP_ICON_DISCONNECT |
                                            FRIDGE_STRIP_ICON_LOWBATT};
    fridge_strip_compose(&full, band);
    for (int y = 0; y < 480; y++) {
        CHECK(((uint8_t)~band[y][0] & (uint8_t)~0x41) == 0);
        CHECK(((uint8_t)~band[y][4] & (uint8_t)~0xF8) == 0);
        // The separator runs rows 8..471 only.
        if (y < 8 || y > 471) CHECK((band[y][0] & 0x40) != 0);
    }
    // The icons (disconnect + low battery here) are centered as one
    // group between the left text (ends at canvas x 184) and the
    // sensors text (starts at 370): group 63 wide -> canvas 245..308,
    // band rows 245..308. The separator alone contributes 75 bits to
    // rows 240..315.
    CHECK(band_ink(band, 240, 315) > 75 + 40);
    // The degree ring is drawn (sensors segment carries ink beyond
    // plain digits would)... structural only: total ink is well above
    // the clock+date baseline.
    CHECK(band_ink(band, 0, 480) > 1500);

    // NULL content composes the separator-only band.
    fridge_strip_compose(NULL, band);
    CHECK(band_ink(band, 0, 480) == 464);

    // Charging (stage 3.14): the icon draws, and the percentage
    // text beside it adds ink.
    static uint8_t band2[480][5];
    fridge_strip_content_t chg = {.icons = FRIDGE_STRIP_ICON_CHARGING};
    fridge_strip_compose(&chg, band);
    unsigned chg_ink = band_ink(band, 0, 480);
    CHECK(chg_ink > 464 + 100);
    fridge_strip_content_t chg_pct = {.icons = FRIDGE_STRIP_ICON_CHARGING,
                                      .batt = "78%"};
    fridge_strip_compose(&chg_pct, band2);
    CHECK(band_ink(band2, 0, 480) > chg_ink + 50);
    // Charging suppresses low battery: adding the LOWBATT bit to a
    // charging band changes nothing.
    fridge_strip_content_t chg_low = {
        .icons = FRIDGE_STRIP_ICON_CHARGING | FRIDGE_STRIP_ICON_LOWBATT,
        .batt = "78%"};
    fridge_strip_compose(&chg_low, band);
    CHECK(memcmp(band, band2, sizeof(band)) == 0);
    // All four bits: faults first, charging last, cap three — the
    // band equals disconnect + stale + charging (low suppressed).
    fridge_strip_content_t all = {.icons = FRIDGE_STRIP_ICON_DISCONNECT |
                                           FRIDGE_STRIP_ICON_STALE |
                                           FRIDGE_STRIP_ICON_LOWBATT |
                                           FRIDGE_STRIP_ICON_CHARGING,
                                  .batt = "78%"};
    fridge_strip_compose(&all, band);
    fridge_strip_content_t three = {.icons = FRIDGE_STRIP_ICON_DISCONNECT |
                                             FRIDGE_STRIP_ICON_STALE |
                                             FRIDGE_STRIP_ICON_CHARGING,
                                    .batt = "78%"};
    fridge_strip_compose(&three, band2);
    CHECK(memcmp(band, band2, sizeof(band)) == 0);
    // The batt text is ignored when the charging icon is not set.
    fridge_strip_content_t stray = {.icons = FRIDGE_STRIP_ICON_STALE,
                                    .batt = "78%"};
    fridge_strip_compose(&stray, band);
    fridge_strip_content_t stale_only = {.icons = FRIDGE_STRIP_ICON_STALE};
    fridge_strip_compose(&stale_only, band2);
    CHECK(memcmp(band, band2, sizeof(band)) == 0);
}

int main(void) {
    test_rtc();
    test_shtc3();
    test_stale();
    test_format();
    test_compose();
    printf("fridge_strip_harness: %d checks passed\n", s_checks);
    return 0;
}
