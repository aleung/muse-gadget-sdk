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

#ifdef __cplusplus
extern "C" {
#endif

// Starts the rocker observer task (CONFIG_HOMEHUB_FRIDGE_FRAME_PULL):
// tilt up / down steps the pulled frame between the manifest's views
// (fridge_pull_step_view). The OK press is deliberately not read — it
// stays reserved for push-to-talk. Call once, next to fridge_pull_start().
void fridge_keys_start(void);

#ifdef __cplusplus
}
#endif
