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

#include "fridge_keys_logic.h"

#include <string.h>

// Advances one line by one sample; returns true when the sample
// completes a press that should step the view.
static bool line_sample(fridge_key_line_t *l, bool pressed, int64_t now_ms) {
    if (pressed != l->raw_pressed) {
        l->raw_pressed = pressed;
        l->raw_since_ms = now_ms;
    }
    if (now_ms - l->raw_since_ms < FRIDGE_KEYS_DEBOUNCE_MS) {
        return false;  // not yet stable at the current raw level
    }
    if (!l->have_stable) {
        // First stable reading: adopt it silently, whatever it is.
        l->have_stable = true;
        l->stable_pressed = pressed;
        l->fired = pressed;  // a press we never saw start must not fire
        return false;
    }
    if (pressed == l->stable_pressed) return false;
    l->stable_pressed = pressed;
    if (!pressed) {
        l->fired = false;  // released: the next press may step again
        return false;
    }
    if (l->fired) return false;  // held: one step per tilt, no repeat
    l->fired = true;
    return true;
}

void fridge_keys_decoder_init(fridge_keys_decoder_t *d) {
    memset(d, 0, sizeof(*d));
}

fridge_key_event_t fridge_keys_decoder_sample(fridge_keys_decoder_t *d,
                                              bool up_pressed,
                                              bool down_pressed,
                                              int64_t now_ms) {
    bool up_step = line_sample(&d->up, up_pressed, now_ms);
    bool down_step = line_sample(&d->down, down_pressed, now_ms);
    // Direction (user, 2026-11-19, firmware 3.8): in the fridge's
    // landscape viewing orientation the vendor-"up" tilt (GPIO4)
    // points at the viewer's RIGHT, and the page indicator lays the
    // views out left-to-right — so a rightward tilt must step to the
    // NEXT view and a leftward tilt to the PREVIOUS one. Before 3.8
    // this mapping was the other way around and felt backwards.
    if (up_step) return FRIDGE_KEY_EVENT_NEXT;
    if (down_step) return FRIDGE_KEY_EVENT_PREV;
    return FRIDGE_KEY_EVENT_NONE;
}
