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
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The view manifest the VM renderer publishes (fridge_pull fetches it):
//     {"views": ["<frame path>", "<frame path>", ...]}
// Frame paths are VM paths relative to the user's home, in the same form
// as CONFIG_HOMEHUB_FRIDGE_FRAME_PATH. This module is pure (no IDF, no
// allocation) so the host tests drive it directly: bytes in, paths out.

#define FRIDGE_VIEWS_MAX 8
// Longest frame path kept, including the NUL. The production paths are
// ~70 bytes; the headroom is for deeper renderer layouts, not essays.
#define FRIDGE_VIEW_PATH_MAX 160

typedef struct {
    unsigned count;  // 1..FRIDGE_VIEWS_MAX in a successfully parsed list
    char paths[FRIDGE_VIEWS_MAX][FRIDGE_VIEW_PATH_MAX];
} fridge_views_t;

// Parses a manifest of FRIDGE_VIEWS_MAX views at most (extra entries are
// validated but dropped). Fails (returns false, `out` untouched) on
// anything malformed: no "views" array, an empty array, a non-string or
// empty entry, an entry that does not fit, bad escapes. Whitespace and
// other keys around the array are fine.
bool fridge_manifest_parse(const char *data, size_t len, fridge_views_t *out);

// The stage-3 manifest metadata the renderer adds next to "views":
//     "generated_at": 1795025853, "content_version": "ec5b9d56f6f59026"
// generated_at is the renderer's epoch-second clock (the gadget syncs
// its clock from it and judges data staleness against it);
// content_version changes only when a frame's bytes change, so the
// gadget can skip re-pulling frames a re-render did not touch. Both
// fields are advisory: each is reported only when present and well
// formed, and a manifest without them (every pre-stage-3 renderer)
// parses to both flags false. Returns true when at least one field was
// found and parsed.
typedef struct {
    bool has_generated_at;
    int64_t generated_at;  // epoch seconds; valid when has_generated_at
    bool has_content_version;
    char content_version[24];  // valid when has_content_version
} fridge_manifest_meta_t;

bool fridge_manifest_parse_meta(const char *data, size_t len,
                                fridge_manifest_meta_t *out);

// View-index stepping with wrap-around. `count` must be >= 1; an
// out-of-range `index` is normalised first, so a stale index left over
// from a longer list can never escape the current one.
unsigned fridge_views_next(unsigned index, unsigned count);
unsigned fridge_views_prev(unsigned index, unsigned count);

// The index of `path` in the list (exact string match), or -1 when it
// is not one of the views. The command layer uses this to recognise a
// server push of a view's own frame (stage 3.9): such a push must not
// be drawn over the panel — the pull task owns what is shown — so the
// push becomes a refresh of the current view instead.
int fridge_views_find(const fridge_views_t *views, const char *path);

// Decodes standard base64 (padding optional, whitespace ignored) into
// out. Returns the byte count, or -1 on an invalid character, a bad
// length, or overflow. For the /fs/read envelope's data_base64 form.
int fridge_base64_decode(const char *in, size_t in_len, uint8_t *out,
                         size_t out_cap);

#ifdef __cplusplus
}
#endif
