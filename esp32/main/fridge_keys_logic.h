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

// Pure gesture decoding for the fridge rocker (fridge_keys.c feeds it
// sampled levels; the host tests drive it directly). One tilt — a
// debounced press of the up or down line — is one view step, emitted on
// the press edge. Holding the rocker does not repeat: the line must be
// seen released before it can step again. The decoder starts unsynced
// per line and adopts the first stable level without firing, so a line
// that reads pressed at boot (unconfigured pin, stuck rocker) can never
// produce a phantom step.

#define FRIDGE_KEYS_DEBOUNCE_MS 30

typedef enum {
    FRIDGE_KEY_EVENT_NONE = 0,
    FRIDGE_KEY_EVENT_PREV,  // down tilt (viewer's left): previous view
    FRIDGE_KEY_EVENT_NEXT,  // up tilt (viewer's right): next view
} fridge_key_event_t;

typedef struct {
    bool raw_pressed;     // last sampled level
    bool stable_pressed;  // debounced level (valid once have_stable)
    bool have_stable;     // the line has synced to a stable level
    bool fired;           // this press already produced its step
    int64_t raw_since_ms; // when the raw level last changed
} fridge_key_line_t;

typedef struct {
    fridge_key_line_t up;
    fridge_key_line_t down;
} fridge_keys_decoder_t;

void fridge_keys_decoder_init(fridge_keys_decoder_t *d);

// Feeds one sample of both lines (true = pressed). Returns at most one
// event; if both lines complete a press in the same sample the up line
// wins and the down line's press is consumed, not queued.
fridge_key_event_t fridge_keys_decoder_sample(fridge_keys_decoder_t *d,
                                              bool up_pressed,
                                              bool down_pressed,
                                              int64_t now_ms);

#ifdef __cplusplus
}
#endif
