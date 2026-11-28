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

// The gadget-owned sidebar (stage 3): clock, kitchen temperature and
// humidity, and fault icons, all maintained on the gadget itself so
// the screen can be trusted at a glance — a running clock means the
// gadget is alive, a frozen one says when it stopped. All pure logic
// lives in fridge_strip_logic.h; this header is the state the rest of
// the firmware talks to.

// fridge_pull calls this on every applied manifest that carries a
// generated_at: the renderer's epoch-second timestamp. It is the
// input to the sidebar's data-staleness judgement, nothing more — the
// gadget's clock itself is kept by SNTP and the onboard RTC, because
// a manifest can be hours old by the time it is fetched.
void fridge_strip_note_manifest(int64_t generated_at);

// The last noted generated_at (0 = no manifest with one yet), and
// whether any has been noted.
int64_t fridge_strip_generated_at(void);
bool fridge_strip_manifest_noted(void);

// Starts the sidebar task: RTC seeding, SNTP clock sync, the sensor
// reads and the band updates. Since stage 3.5 this is NOT called at
// app bring-up: fridge_pull calls it once the first frame has been
// drawn (or after a fallback delay), because the sidebar's stack and
// activity in the boot window starved the image fetch's allocation
// gate on stage 3 builds. Idempotent; returns whether the task is
// running.
bool fridge_strip_start(void);

#ifdef __cplusplus
}
#endif
