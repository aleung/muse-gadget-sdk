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

// Pure sidebar logic for fridge_strip (see fridge_strip_logic.h).

#include "fridge_strip_logic.h"

#include <string.h>

#include "pixel_font.h"

// ---- BCD / PCF85063 ---------------------------------------------------

static bool bcd_decode(uint8_t b, unsigned *out) {
    unsigned hi = b >> 4, lo = b & 0x0F;
    if (hi > 9 || lo > 9) return false;
    *out = hi * 10 + lo;
    return true;
}

static uint8_t bcd_encode(unsigned v) {
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

bool fridge_rtc_pack(const fridge_rtc_time_t *t, uint8_t out[7]) {
    if (!t || !out) return false;
    if (t->second > 59 || t->minute > 59 || t->hour > 23) return false;
    if (t->day < 1 || t->day > 31) return false;
    if (t->month < 1 || t->month > 12) return false;
    if (t->year < 2000 || t->year > 2099) return false;
    if (t->weekday > 6) return false;
    out[0] = bcd_encode(t->second);  // OSF (bit 7) written clear
    out[1] = bcd_encode(t->minute);
    out[2] = bcd_encode(t->hour);
    out[3] = bcd_encode(t->day);
    out[4] = (uint8_t)t->weekday;
    out[5] = bcd_encode(t->month);
    out[6] = bcd_encode(t->year - 2000);
    return true;
}

bool fridge_rtc_unpack(const uint8_t in[7], fridge_rtc_time_t *t) {
    if (!in || !t) return false;
    if (in[0] & 0x80) return false;  // OSF: the oscillator stopped
    fridge_rtc_time_t v;
    unsigned year = 0;
    if (!bcd_decode((uint8_t)(in[0] & 0x7F), &v.second)) return false;
    if (!bcd_decode((uint8_t)(in[1] & 0x7F), &v.minute)) return false;
    if (!bcd_decode((uint8_t)(in[2] & 0x3F), &v.hour)) return false;
    if (!bcd_decode((uint8_t)(in[3] & 0x3F), &v.day)) return false;
    v.weekday = in[4] & 0x07;
    if (!bcd_decode((uint8_t)(in[5] & 0x1F), &v.month)) return false;
    if (!bcd_decode(in[6], &year)) return false;
    v.year = 2000 + year;
    if (v.second > 59 || v.minute > 59 || v.hour > 23) return false;
    if (v.day < 1 || v.day > 31) return false;
    if (v.month < 1 || v.month > 12) return false;
    if (v.weekday > 6) return false;
    *t = v;
    return true;
}

// ---- SHTC3 --------------------------------------------------------------

static uint8_t shtc3_crc(const uint8_t *data, size_t len) {
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31)
                               : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

bool fridge_shtc3_decode(const uint8_t raw[6], float *temp_c, float *rh_pct) {
    if (!raw || !temp_c || !rh_pct) return false;
    if (shtc3_crc(raw, 2) != raw[2] || shtc3_crc(raw + 3, 2) != raw[5]) {
        return false;
    }
    uint16_t raw_t = (uint16_t)((raw[0] << 8) | raw[1]);
    uint16_t raw_rh = (uint16_t)((raw[3] << 8) | raw[4]);
    float t = -45.0f + 175.0f * (float)raw_t / 65536.0f;
    float rh = 100.0f * (float)raw_rh / 65536.0f;
    if (t != t || rh != rh) return false;  // NaN guard
    if (t < -45.0f || t > 130.0f || rh < 0.0f || rh > 100.0f) return false;
    *temp_c = t;
    *rh_pct = rh;
    return true;
}

// ---- Staleness ------------------------------------------------------------

bool fridge_data_stale(bool manifest_loaded, int64_t generated_at,
                       int64_t now_epoch) {
    if (!manifest_loaded || generated_at <= 0) return false;
    if (now_epoch <= generated_at) return false;  // clock behind: no verdict
    return now_epoch - generated_at > FRIDGE_STALE_AFTER_SEC;
}

// ---- Text segments ----------------------------------------------------------

static void put2(char *p, unsigned v) {
    p[0] = (char)('0' + (v / 10) % 10);
    p[1] = (char)('0' + v % 10);
}

void fridge_strip_format_clock(char out[6], bool synced, unsigned hour,
                               unsigned minute) {
    if (!synced) {
        memcpy(out, "--:--", 6);
        return;
    }
    put2(out, hour % 24);
    out[2] = ':';
    put2(out + 3, minute % 60);
    out[5] = '\0';
}

void fridge_strip_format_date(char out[10], unsigned month, unsigned day,
                              unsigned weekday) {
    static const char *const names[7] = {"Sun", "Mon", "Tue", "Wed",
                                         "Thu", "Fri", "Sat"};
    put2(out, month);
    out[2] = '-';
    put2(out + 3, day);
    out[5] = ' ';
    memcpy(out + 6, names[weekday % 7], 3);
    out[9] = '\0';
}

void fridge_strip_format_sensors(char out[16], bool valid, float temp_c,
                                 float rh_pct) {
    if (!valid) {
        out[0] = '\0';
        return;
    }
    // One decimal of temperature, rounded half away from zero, without
    // printf's float support.
    int t10 = (int)(temp_c * 10.0f + (temp_c >= 0 ? 0.5f : -0.5f));
    int rh = (int)(rh_pct + 0.5f);
    if (rh < 0) rh = 0;
    if (rh > 100) rh = 100;
    char *p = out;
    unsigned mag;
    if (t10 < 0) {
        *p++ = '-';
        mag = (unsigned)-t10;
    } else {
        mag = (unsigned)t10;
    }
    if (mag >= 100) *p++ = (char)('0' + (mag / 100) % 10);
    *p++ = (char)('0' + (mag / 10) % 10);
    *p++ = '.';
    *p++ = (char)('0' + mag % 10);
    *p++ = FRIDGE_STRIP_DEGREE;
    *p++ = ' ';
    if (rh >= 100) *p++ = '1';
    if (rh >= 10) *p++ = (char)('0' + (rh / 10) % 10);
    *p++ = (char)('0' + rh % 10);
    *p++ = '%';
    *p = '\0';
}

void fridge_strip_format_batt(char out[5], unsigned pct) {
    if (pct > 100) pct = 100;
    char *p = out;
    if (pct >= 100) *p++ = '1';
    if (pct >= 10) *p++ = (char)('0' + (pct / 10) % 10);
    *p++ = (char)('0' + pct % 10);
    *p++ = '%';
    *p = '\0';
}

// ---- The composer -------------------------------------------------------------

// The strip is composed in "reading space" — a 480x30 canvas whose +x
// runs along the band — then rotated into the band's framebuffer
// space. The band is written by the e-ink seam at framebuffer
// x in [760, 800) (see muse_eink_ui.cpp), the edge where the server
// renderer's strip sits when the panel is held in its working
// orientation; the first stage-3 build had the band on the opposite
// edge reading the wrong way (user photo, 2026-11-18), so the
// rotation is 180 degrees from the naive mapping: canvas (cx, cy)
// lands at band (36 - cy, cx).
#define CANVAS_W 480
#define CANVAS_H 30
#define CANVAS_ROW_BYTES (CANVAS_W / 8)

// Glyphs are scaled x2 horizontally, x3 vertically (10x24 px in the
// 30 px band, 12 px advance). Uniform scale 3 read visibly larger
// than the frame's own strip (user photo, 2026-11-18); uniform
// scale 2 (10x16) left the band looking mostly empty — the small
// glyphs made the whitespace dominate (user, 2026-11-18). The
// anisotropic scale fills the band height like the server strip
// did while keeping the horizontal footprint of scale 2.
#define GLYPH_SCALE_X 2
#define GLYPH_SCALE_Y 3
#define GLYPH_W (PIXEL_FONT_WIDTH * GLYPH_SCALE_X)   // 10
#define GLYPH_H (PIXEL_FONT_HEIGHT * GLYPH_SCALE_Y)  // 24
#define GLYPH_ADV (GLYPH_W + 2)                      // 12
#define DEGREE_ADV 10
#define TEXT_Y ((CANVAS_H - GLYPH_H) / 2)            // 3

static void canvas_plot(uint8_t canvas[CANVAS_H][CANVAS_ROW_BYTES], int x,
                        int y) {
    if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H) return;
    canvas[y][x / 8] |= (uint8_t)(0x80 >> (x & 7));
}

static int glyph_advance(char c) {
    return c == FRIDGE_STRIP_DEGREE ? DEGREE_ADV : GLYPH_ADV;
}

static int text_width(const char *s) {
    int w = 0;
    for (; *s; s++) w += glyph_advance(*s);
    return w > 0 ? w - 2 : 0;  // no trailing spacing on the last glyph
}

// Draws one glyph at canvas (x, TEXT_Y); returns the advance used.
static int canvas_glyph(uint8_t canvas[CANVAS_H][CANVAS_ROW_BYTES], int x,
                        char c) {
    if (c == FRIDGE_STRIP_DEGREE) {
        // A small ring at the top of the glyph cell.
        for (int dy = 0; dy < 7; dy++) {
            for (int dx = 0; dx < 7; dx++) {
                if (dx == 0 || dx == 6 || dy == 0 || dy == 6) {
                    canvas_plot(canvas, x + dx, TEXT_Y + dy);
                }
            }
        }
        return DEGREE_ADV;
    }
    if (c < PIXEL_FONT_FIRST || c > PIXEL_FONT_LAST) return GLYPH_ADV;
    const uint8_t *glyph = pixel_font[(unsigned char)c - PIXEL_FONT_FIRST];
    for (int col = 0; col < PIXEL_FONT_WIDTH; col++) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < PIXEL_FONT_HEIGHT; row++) {
            if (!(bits & (1u << row))) continue;
            for (int sy = 0; sy < GLYPH_SCALE_Y; sy++) {
                for (int sx = 0; sx < GLYPH_SCALE_X; sx++) {
                    canvas_plot(canvas, x + col * GLYPH_SCALE_X + sx,
                                TEXT_Y + row * GLYPH_SCALE_Y + sy);
                    // Faux bold (user, 2026-11-18, stage 3.2): the
                    // pixel font's single-pixel strokes read thin on
                    // the panel, so every block is also plotted one
                    // pixel to the right, widening strokes from 2 px
                    // to 3 px inside the existing advance.
                    canvas_plot(canvas, x + col * GLYPH_SCALE_X + sx + 1,
                                TEXT_Y + row * GLYPH_SCALE_Y + sy);
                }
            }
        }
    }
    return GLYPH_ADV;
}

static void canvas_text(uint8_t canvas[CANVAS_H][CANVAS_ROW_BYTES], int x,
                        const char *s) {
    for (; *s; s++) x += canvas_glyph(canvas, x, *s);
}

// Icon bitmaps: the user's own pixel designs (spec sheet sent
// 2026-11-18), extracted cell-for-cell from his grids. Each icon is
// 30 rows tall (the full canvas height, 3 px padding included); bit
// (width-1-col) of a row word is ink at (col, row). The group is
// centered dynamically in fridge_strip_compose().
#define ICON_GAP 4
#define ICON_W_DISCONNECT 23
#define ICON_W_STALE 25
#define ICON_W_LOWBATT 36
#define ICON_W_CHARGING 23
#define BATT_TEXT_GAP 2  // px between the charging icon and its "78%"

static const uint64_t ICON_DISCONNECT[30] = {
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x100000ULL,
    0x18ff00ULL,
    0x0dffe0ULL,
    0x06c1f0ULL,
    0x1b003cULL,
    0x39800eULL,
    0x70df07ULL,
    0x236fc2ULL,
    0x0731f0ULL,
    0x0e1878ULL,
    0x040c10ULL,
    0x006600ULL,
    0x00f300ULL,
    0x01c180ULL,
    0x0080c0ULL,
    0x001860ULL,
    0x003c30ULL,
    0x003c18ULL,
    0x00180cULL,
    0x000004ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
};

static const uint64_t ICON_STALE[30] = {
    0x0000000ULL,
    0x0000000ULL,
    0x000fe00ULL,
    0x003ff80ULL,
    0x00f01e4ULL,
    0x01c0074ULL,
    0x038103cULL,
    0x030101cULL,
    0x060107cULL,
    0x0601000ULL,
    0x0601000ULL,
    0x0c01000ULL,
    0x0c01007ULL,
    0x0c01fc7ULL,
    0x0c01fc7ULL,
    0x0c00007ULL,
    0x0c00007ULL,
    0x0c00007ULL,
    0x0600007ULL,
    0x0600007ULL,
    0x0300000ULL,
    0x0380020ULL,
    0x01c0067ULL,
    0x00f01c7ULL,
    0x003ff87ULL,
    0x000fe00ULL,
    0x0000000ULL,
    0x0000000ULL,
    0x0000000ULL,
    0x0000000ULL,
};

static const uint64_t ICON_LOWBATT[30] = {
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x1ffffffe0ULL,
    0x3fffffff0ULL,
    0x700000038ULL,
    0x678000018ULL,
    0x6f8060018ULL,
    0x6f806001cULL,
    0x6f806001eULL,
    0x6f806001eULL,
    0x6f806001eULL,
    0x6f806001eULL,
    0x6f806001eULL,
    0x6f800001eULL,
    0x6f800001eULL,
    0x6f806001cULL,
    0x6f8060018ULL,
    0x678000018ULL,
    0x700000038ULL,
    0x3fffffff0ULL,
    0x1ffffffe0ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
    0x000000000ULL,
};

// Charging: the user's design sheet of 2026-12-01 (battery outline
// with a lightning bolt), extracted cell-for-cell like the others;
// archived in icon-bitmaps.json. Only this icon was adopted from
// that sheet — the three existing icons stay as they were (user).
static const uint64_t ICON_CHARGING[30] = {
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000200ULL,
    0x000600ULL,
    0x000400ULL,
    0x1fddf0ULL,
    0x203c08ULL,
    0x203c08ULL,
    0x20780eULL,
    0x20780eULL,
    0x20ff8eULL,
    0x21ff0eULL,
    0x201e0eULL,
    0x201e0eULL,
    0x203c08ULL,
    0x203808ULL,
    0x1fb3f0ULL,
    0x002000ULL,
    0x004000ULL,
    0x004000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
    0x000000ULL,
};

static void icon_blit(uint8_t cv[CANVAS_H][CANVAS_ROW_BYTES], int x,
                      const uint64_t *rows, int w) {
    for (int r = 0; r < CANVAS_H; r++) {
        for (int c = 0; c < w; c++) {
            if (rows[r] & (1ULL << (w - 1 - c))) canvas_plot(cv, x + c, r);
        }
    }
}

static void icon_disconnect(uint8_t cv[CANVAS_H][CANVAS_ROW_BYTES], int x) {
    icon_blit(cv, x, ICON_DISCONNECT, ICON_W_DISCONNECT);
}

static void icon_stale(uint8_t cv[CANVAS_H][CANVAS_ROW_BYTES], int x) {
    icon_blit(cv, x, ICON_STALE, ICON_W_STALE);
}

static void icon_lowbatt(uint8_t cv[CANVAS_H][CANVAS_ROW_BYTES], int x) {
    icon_blit(cv, x, ICON_LOWBATT, ICON_W_LOWBATT);
}

static void icon_charging(uint8_t cv[CANVAS_H][CANVAS_ROW_BYTES], int x) {
    icon_blit(cv, x, ICON_CHARGING, ICON_W_CHARGING);
}

// ---- Composition -----------------------------------------------------------------

// Layout (user, 2026-11-18): date+time grouped at the start, icons in
// the middle, temperature/humidity at the end.
#define SLOT_LEFT_X 4
#define SLOT_RIGHT_END 476

void fridge_strip_compose(
    const fridge_strip_content_t *content,
    uint8_t band[FRIDGE_STRIP_BAND_ROWS][FRIDGE_STRIP_BAND_ROW_BYTES]) {
    uint8_t canvas[CANVAS_H][CANVAS_ROW_BYTES];
    memset(canvas, 0, sizeof(canvas));
    memset(band, 0xFF, FRIDGE_STRIP_BAND_ROWS * FRIDGE_STRIP_BAND_ROW_BYTES);
    if (content) {
        int lx = SLOT_LEFT_X;
        if (content->date) {
            canvas_text(canvas, lx, content->date);
            lx += text_width(content->date) + GLYPH_ADV;
        }
        if (content->clock) {
            canvas_text(canvas, lx, content->clock);
            lx += text_width(content->clock);
        }
        int right_start = SLOT_RIGHT_END;
        if (content->sensors && content->sensors[0]) {
            int w = text_width(content->sensors);
            canvas_text(canvas, SLOT_RIGHT_END - w, content->sensors);
            right_start = SLOT_RIGHT_END - w;
        }
        // Icons as one group, dynamically centered between the left
        // and right texts so the whitespace on both sides is equal,
        // however many icons are showing (user, 2026-11-18).
        // Display policy (user, 2026-12-01): faults first, charging
        // last; at most three show; charging suppresses low battery —
        // the percentage beside it says more than the warning would,
        // and a battery on charge is not an emergency.
        bool show_disc = (content->icons & FRIDGE_STRIP_ICON_DISCONNECT);
        bool show_stale = (content->icons & FRIDGE_STRIP_ICON_STALE);
        bool show_low = (content->icons & FRIDGE_STRIP_ICON_LOWBATT);
        bool show_chg = (content->icons & FRIDGE_STRIP_ICON_CHARGING);
        if (show_chg) show_low = false;
        int n_icons = (show_disc ? 1 : 0) + (show_stale ? 1 : 0)
                    + (show_low ? 1 : 0) + (show_chg ? 1 : 0);
        if (n_icons > 3) {  // unreachable while charging suppresses
            show_chg = false;  // low battery; keep the cap honest
            n_icons = 3;
        }
        const char *batt = show_chg ? content->batt : NULL;
        int group_w = 0;
        if (show_disc) group_w += ICON_W_DISCONNECT;
        if (show_stale) group_w += ICON_W_STALE;
        if (show_low) group_w += ICON_W_LOWBATT;
        if (show_chg) group_w += ICON_W_CHARGING;
        if (n_icons > 1) group_w += ICON_GAP * (n_icons - 1);
        if (batt) group_w += BATT_TEXT_GAP + text_width(batt);
        int ix = lx + (right_start - lx - group_w) / 2;
        if (ix < lx) ix = lx;
        if (show_disc) {
            icon_disconnect(canvas, ix);
            ix += ICON_W_DISCONNECT + ICON_GAP;
        }
        if (show_stale) {
            icon_stale(canvas, ix);
            ix += ICON_W_STALE + ICON_GAP;
        }
        if (show_low) {
            icon_lowbatt(canvas, ix);
            ix += ICON_W_LOWBATT + ICON_GAP;
        }
        if (show_chg) {
            icon_charging(canvas, ix);
            if (batt) canvas_text(canvas, ix + ICON_W_CHARGING
                                              + BATT_TEXT_GAP,
                                  batt);
        }
    }
    // Rotate into band space: canvas (cx, cy) -> band (36 - cy, cx),
    // ink clearing the white bit. (36 - cy is 39 - (3 + cy): the
    // content zone mirrors inside the 40 px band, separator side
    // included.)
    for (int cy = 0; cy < CANVAS_H; cy++) {
        for (int cx = 0; cx < CANVAS_W; cx++) {
            if (!(canvas[cy][cx / 8] & (0x80 >> (cx & 7)))) continue;
            int bx = 36 - cy;
            int by = cx;
            band[by][bx / 8] &= (uint8_t)~(0x80 >> (bx & 7));
        }
    }
    // The separator line, at band x = 1 (the content side of the band,
    // matching the renderer's separator once the seam places the
    // band at framebuffer x in [760, 800): 760 + 1 = 761, one pixel
    // inside the frame edge of the strip zone).
    for (int y = 8; y < FRIDGE_STRIP_BAND_ROWS - 8; y++) {
        band[y][1 / 8] &= (uint8_t)~(0x80 >> (1 & 7));
    }
}
