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

// Starts the frame pull task (CONFIG_HOMEHUB_FRIDGE_FRAME_PULL). The gadget
// fetches frames from the VM itself — the same fetch display.draw_file
// uses — whenever a manifest read (boot, session return, push, rocker)
// shows a content_version different from the panel's (stage 3.26,
// version-driven; no pull interval). Call once, after noise_ctrl_init();
// the task waits for setup and the session on its own, and a failed pull
// retries after a backoff.
//
// The task also fetches the view manifest at
// CONFIG_HOMEHUB_FRIDGE_VIEWS_PATH whenever the session comes up and draws
// the current view from it; without a usable manifest the list is the one
// built-in frame path above.
void fridge_pull_start(void);

// Steps the current view by `step` (+1 = next, -1 = previous, wrapping
// around the manifest's list) and pulls that view's frame as soon as the
// session allows. Safe to call from any task: steps accumulate in an
// atomic counter and the pull task is notified, so a tilt is applied
// within milliseconds, not at the next poll. With a one-view list this
// is a no-op.
void fridge_pull_step_view(int step);

// Stage 3.9: server pushes (display.draw_file) versus the view state.
// A push draws whatever file it names directly, bypassing this task —
// so a push of the first view's frame left the panel showing view 1
// while the task still held the user's current view, and the next
// rocker tilt stepped from the stale index (panel jumped two views).
// The command layer therefore asks, before drawing:
//
// True when `path` is one of the current view list's frame paths.
// Safe to call from any task (the list is mutex-guarded; it changes
// only when a manifest is applied).
bool fridge_pull_path_is_view(const char *path);

// Asks the pull task to re-read the manifest and re-draw the CURRENT
// view at once. The command layer calls this instead of drawing when
// a push names a view's own frame: the push's news is "the frames
// changed", and the panel keeps showing the view the user is on,
// refreshed. Safe to call from any task.
void fridge_pull_request_refresh(void);

// Stage 3.26 observability counters (since boot, RAM-only) for
// device.health: successful manifest applies, and presented fetches
// started because the version differed.
unsigned fridge_pull_manifest_read_count(void);
unsigned fridge_pull_version_pull_count(void);

#ifdef __cplusplus
}
#endif
