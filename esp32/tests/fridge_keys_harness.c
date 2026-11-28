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

// Drives fridge_keys_logic.c with scripted level sequences: one tilt is
// one step (on the press edge, after debounce), holding never repeats,
// bounce never double-steps, and a line that reads pressed from the
// very first sample syncs silently instead of firing a phantom step.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "fridge_keys_logic.h"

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

// Feeds a constant level for `ms` in 10 ms samples; returns the number
// of events seen and (via last) the last one.
static int feed(fridge_keys_decoder_t *d, bool up, bool down, int64_t *t,
                int ms, fridge_key_event_t *last) {
    int events = 0;
    for (int i = 0; i < ms; i += 10) {
        *t += 10;
        fridge_key_event_t ev = fridge_keys_decoder_sample(d, up, down, *t);
        if (ev != FRIDGE_KEY_EVENT_NONE) {
            events++;
            *last = ev;
        }
    }
    return events;
}

static void test_clean_tilts(void) {
    fridge_keys_decoder_t d;
    fridge_keys_decoder_init(&d);
    fridge_key_event_t last = FRIDGE_KEY_EVENT_NONE;
    int64_t t = 0;
    // Idle, released: syncs, nothing fires.
    CHECK(feed(&d, false, false, &t, 200, &last) == 0);
    // Down tilt: exactly one PREV, on the press.
    CHECK(feed(&d, false, true, &t, 100, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_PREV);
    // Held for seconds: no auto-repeat.
    CHECK(feed(&d, false, true, &t, 3000, &last) == 0);
    // Release, then up tilt: exactly one NEXT.
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    CHECK(feed(&d, true, false, &t, 100, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_NEXT);
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    // And again: a fresh press after release steps again.
    CHECK(feed(&d, true, false, &t, 100, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_NEXT);
}

static void test_bounce(void) {
    fridge_keys_decoder_t d;
    fridge_keys_decoder_init(&d);
    fridge_key_event_t last = FRIDGE_KEY_EVENT_NONE;
    int64_t t = 0;
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    // 20 ms of bounce on the down line, then a steady press.
    int events = 0;
    for (int i = 0; i < 4; i++) {
        t += 5;
        if (fridge_keys_decoder_sample(&d, false, i % 2 == 0, t)
            != FRIDGE_KEY_EVENT_NONE) {
            events++;
        }
    }
    events += feed(&d, false, true, &t, 200, &last);
    CHECK(events == 1);
    CHECK(last == FRIDGE_KEY_EVENT_PREV);
    // Bounce on release does not re-arm early either: steady release,
    // brief re-press inside the debounce window, release again — still
    // just the one step, and the line can step once it is really pressed.
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    CHECK(feed(&d, false, true, &t, 20, &last) == 0);
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    CHECK(feed(&d, false, true, &t, 100, &last) == 1);
}

static void test_boot_pressed_syncs_silently(void) {
    fridge_keys_decoder_t d;
    fridge_keys_decoder_init(&d);
    fridge_key_event_t last = FRIDGE_KEY_EVENT_NONE;
    int64_t t = 0;
    // The up line reads pressed from the first sample (pin not yet
    // pulled up, rocker resting on it): no step, however long it lasts.
    CHECK(feed(&d, true, false, &t, 1000, &last) == 0);
    // Release, then a genuine press: steps normally.
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    CHECK(feed(&d, true, false, &t, 100, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_NEXT);
}

static void test_both_lines(void) {
    fridge_keys_decoder_t d;
    fridge_keys_decoder_init(&d);
    fridge_key_event_t last = FRIDGE_KEY_EVENT_NONE;
    int64_t t = 0;
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    // Both complete a press in the same window: one event (up wins),
    // and the down press is consumed, not queued behind it.
    CHECK(feed(&d, true, true, &t, 200, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_NEXT);
    CHECK(feed(&d, true, true, &t, 500, &last) == 0);
    // Releasing only down and pressing it again steps PREV as usual.
    CHECK(feed(&d, true, false, &t, 100, &last) == 0);
    CHECK(feed(&d, true, true, &t, 100, &last) == 1);
    CHECK(last == FRIDGE_KEY_EVENT_PREV);
}

static void test_short_tap_between_polls(void) {
    fridge_keys_decoder_t d;
    fridge_keys_decoder_init(&d);
    fridge_key_event_t last = FRIDGE_KEY_EVENT_NONE;
    int64_t t = 0;
    CHECK(feed(&d, false, false, &t, 100, &last) == 0);
    // A 40 ms tap — longer than the debounce, shorter than the slow
    // poll: sampled coarsely (one sample inside the tap), it still
    // counts exactly once.
    t += 250;
    CHECK(fridge_keys_decoder_sample(&d, false, true, t)
          == FRIDGE_KEY_EVENT_NONE);  // press seen, debounce pending
    t += 40;
    CHECK(fridge_keys_decoder_sample(&d, false, true, t)
          == FRIDGE_KEY_EVENT_PREV);
    t += 250;
    CHECK(fridge_keys_decoder_sample(&d, false, false, t)
          == FRIDGE_KEY_EVENT_NONE);
    (void)last;
}

int main(void) {
    test_clean_tilts();
    test_bounce();
    test_boot_pressed_syncs_silently();
    test_both_lines();
    test_short_tap_between_polls();
    printf("fridge_keys_harness: %d checks passed\n", s_checks);
    return 0;
}
