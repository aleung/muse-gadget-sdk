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

// Device-initiated frame pull: a fridge-mounted gadget has nobody to push
// display.draw_file after a power cut — it boots to its Ready screen and
// stays there. With CONFIG_HOMEHUB_FRIDGE_FRAME_PULL the gadget pulls the
// frame itself instead, over the same image_fetch_start_vm() path a
// draw_file command takes (GET /fs/raw/<path> on the Link session, decoded
// and drawn by the download task). The VM only has to keep the file at
// CONFIG_HOMEHUB_FRIDGE_FRAME_PATH current.
//
// Schedule: once the session is up after boot, then every
// CONFIG_HOMEHUB_FRIDGE_FRAME_PULL_INTERVAL_MIN minutes, and once more when
// a session returns after a long absence. A pull that cannot start, or a
// fetch that fails, is only logged — the current screen stays — and the
// next attempt comes after FRIDGE_PULL_RETRY_US instead of the interval,
// so a transient at boot cannot leave the Ready screen up for hours.
//
// Views: the renderer on the VM publishes a manifest
// (CONFIG_HOMEHUB_FRIDGE_VIEWS_PATH, {"views": ["<frame path>", ...]})
// naming the frames the rocker switches between — full view, urgent-only,
// restock list, whatever the renderer offers. The gadget fetches the
// manifest when the session comes up (boot, and again on every return),
// holds the list and the current index in RAM only, and every scheduled
// pull draws the CURRENT view. fridge_pull_step_view() (the rocker task,
// fridge_keys.c) steps the index with wrap-around and pulls the new view
// at once. If the manifest cannot be fetched or parsed the gadget keeps
// whatever list it has — at boot, the single built-in frame path, which
// is exactly the pre-views behaviour. Until a manifest has loaded once,
// a failed fetch retries every ~30 s and once more before any scheduled
// pull: the boot fetch races session setup, and losing that race must
// not strand the gadget on the fallback list for the whole session.
// Once a manifest has loaded, failures retry on the 5-minute delay.
// Stage 3: the manifest is also re-read on the pull interval in a
// steady session — its generated_at feeds the sidebar's staleness
// judgement — and a periodic pull whose view already shows the
// manifest's content_version is skipped outright (a re-render that
// changed no frame's bytes must not cost a panel refresh).
//
// Stage 3.13: while the manifest carries a content_version, a want is
// served by a prefetch chain instead of a lone fetch: every view's
// frame is fetched (the current view first), dithered and
// snapshotted into the e-ink UI's slot cache, tagged with the
// version it was fetched under. Only the fetch the panel needs at
// that moment is presented; the rest are held (see
// muse_eink_fridge_hold). A rocker step whose target slot is fresh
// is then shown from the cache at once — no fetch, no wait — and
// the manifest is re-read in the background to catch a version the
// event channel missed. Without a content_version nothing is
// tagged or cached and pulls behave exactly as before.

#include "fridge_pull.h"

#include "sdkconfig.h"

#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL

#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "config_store.h"
#include "fridge_strip.h"
#include "fridge_views.h"
#include "image_fetch.h"
#include "muse_boot_diag.h"
#include "muse_settings.h"
#include "noise_control.h"

static const char *TAG = "link.fridge";

// How often the task wakes to check its schedule.
#define FRIDGE_PULL_POLL_MS 5000
// Retry delay after an attempt that could not start or a fetch that
// failed, in place of the full interval.
#define FRIDGE_PULL_RETRY_US (5LL * 60 * 1000000)
// Retry delay after a failed manifest fetch while no manifest has ever
// loaded (the gadget is still on the built-in fallback list). The boot
// fetch can lose a race with session setup — the daemon request is
// refused while another setup operation is active — so until the first
// success the retry is short; afterwards FRIDGE_PULL_RETRY_US applies,
// as before.
#define FRIDGE_MANIFEST_RETRY_FAST_US (30LL * 1000 * 1000)
// Boot phase: until the first frame has been drawn since boot, a
// failed frame fetch retries after this QUIET delay. Stage 3.3 tried
// 5 s here (matching the poll) and regressed cold boots: the internal
// heap is at its most fragmented in the first minutes (Wi-Fi + Noise
// setup churn), the image fetch's allocation gate needs a contiguous
// block that only appears once boot temporaries are freed, and an
// attempt every 5 s keeps churning the heap so the block never
// coalesces — two boots on 2026-11-19 sat on the setup screen for
// ~10 minutes, while the pre-3.3 builds (a failed first fetch then
// waited out the 5-minute steady delay in silence) never showed it.
// 60 s leaves the heap alone to settle and still bounds the wait far
// below the old 5-minute trap; once the main screen is up, the
// steady-state delays apply again.
#define FRIDGE_BOOT_RETRY_US (60LL * 1000 * 1000)
// A fetch that could not start because another download is running
// ("busy") retries almost at once: the running download finishes in
// seconds, and a rocker step that met it must not fall into the
// minutes-long failure delay (2026-11-19: tilts felt dead until the
// penalty lapsed).
#define FRIDGE_BUSY_RETRY_US (2LL * 1000 * 1000)
// Stage 3.5: if no frame has been drawn by this long after the pull
// task starts, the sidebar starts anyway — an offline boot still
// gets its clock and proof-of-life strip. By then the boot heap has
// long settled, so the sidebar costs the fetch gate nothing.
#define FRIDGE_STRIP_DEFER_US (180LL * 1000 * 1000)
// A session returning sooner than this after the last attempt does not
// re-pull on its own; the periodic cycle covers it. Keeps a flapping
// connection from refreshing the panel over and over.
#define FRIDGE_PULL_RECONNECT_MIN_US (15LL * 60 * 1000000)
// The auto-sleep the user picked for the appliance (60 s, 2026-11-27),
// pinned at pull start (see fridge_pull_start).
#define FRIDGE_SLEEP_S 60

// ---- View state ------------------------------------------------------------

// The current view list and index. Written by the pull task only
// (rocker steps arrive via s_step_pending). Stage 3.9 adds one outside
// reader — the command layer asking whether a pushed path is a view's
// frame (fridge_pull_path_is_view) — so the list swap in
// fridge_pull_refresh_manifest() and that reader hold s_views_lock.
// The pull task's own reads need no lock: it is the only writer.
// Until a manifest says otherwise this is the one built-in view.
static fridge_views_t s_views = {
    .count = 1,
    .paths = {CONFIG_HOMEHUB_FRIDGE_FRAME_PATH},
};
static unsigned s_view_index;  // into s_views; starts at the first view
static SemaphoreHandle_t s_views_lock;

// ---- Manifest metadata (stage 3) --------------------------------------

// The renderer's generated_at and content_version from the last
// applied manifest (see fridge_manifest_parse_meta). generated_at goes
// straight to the sidebar module, which judges data staleness with it.
// content_version lets a periodic pull skip the frame fetch when the
// renderer has re-rendered (or not) without changing any frame's
// bytes: the panel already shows exactly those bytes.
static char s_content_version[24];  // "" = no version known
static int64_t s_last_manifest_ok_us;  // last successful fetch (timer us)

// The frame the panel was last told to draw by a pull: written by
// fridge_pull_done (download task) just before it bumps s_result_seq,
// read by the pull task only when it processes that bump — the
// sequence bump is what publishes these fields.
static unsigned s_pending_index;
static char s_pending_version[24];
static bool s_pending_presented;  // the in-flight fetch is (or was)
                                  // presented on completion; a held
                                  // prefetch fetch is not, and must
                                  // not publish the drawn state
static unsigned s_drawn_index;
static char s_drawn_version[24];
static bool s_drawn_valid;

// ---- Prefetch cache (stage 3.13) --------------------------------------

// Every view's dithered frame, snapshotted in the e-ink UI and tagged
// with the content_version it was fetched under. A slot is fresh when
// its tag matches the last manifest's version; anything else is
// refetched by the chain in the pull task. The cache lives only while
// the manifest carries a content_version at all — without one there
// is nothing trustworthy to tag snapshots by, and pulls behave
// exactly as before stage 3.13.
static char s_slot_version[FRIDGE_VIEWS_MAX][24];
static bool s_slot_valid[FRIDGE_VIEWS_MAX];

// The e-ink UI's pulled-frame cache (components/muse/eink/
// muse_eink_ui.cpp): while the hold is on, a completed fetch is
// dithered but not presented; store() snapshots the bits into a
// slot; show() presents a slot at once.
extern void muse_eink_fridge_hold(bool on);
extern bool muse_eink_fridge_cache_store(unsigned slot);
extern bool muse_eink_fridge_cache_show(unsigned slot);
// Stage 3.23: arm (or disarm) the RF quiet window for the next
// presented fetch's present (see muse_eink_ui.cpp). Armed exactly
// for fetches that will be presented; a failed fetch disarms.
extern void muse_eink_fridge_quiet_arm(bool on);

// Rocker steps waiting to be applied (+1 per next tilt, -1 per previous).
static atomic_int s_step_pending;
static TaskHandle_t s_pull_task;  // for waking the pull task on a step

void fridge_pull_step_view(int step) {
    if (!step) return;
    atomic_fetch_add(&s_step_pending, step);
    TaskHandle_t task = s_pull_task;
    if (task) xTaskNotifyGive(task);
}

// A server push of a view's own frame is waiting to become a refresh
// of the current view (stage 3.9; see fridge_pull.h).
static atomic_bool s_refresh_pending;

bool fridge_pull_path_is_view(const char *path) {
    if (!path || !s_views_lock) return false;
    xSemaphoreTake(s_views_lock, portMAX_DELAY);
    bool found = fridge_views_find(&s_views, path) >= 0;
    xSemaphoreGive(s_views_lock);
    return found;
}

void fridge_pull_request_refresh(void) {
    atomic_store(&s_refresh_pending, true);
    TaskHandle_t task = s_pull_task;
    if (task) xTaskNotifyGive(task);
}

// ---- Reading a small file from the VM (GET /fs/raw) -----------------------

// The manifest comes down the same transport as the frames themselves:
// a GET /fs/raw/<path> daemon request with a Range header — the shape
// image_fetch's vm_get_range() proves on this device with every pull
// and push. Stage 2 fetched the manifest with POST /fs/read instead,
// and on hardware that failed deterministically: at boot (racing
// session setup) and again on every retry on a settled session, while
// /fs/raw GETs never failed. The /fs/read handling mirrored the SDK's
// own harness and image_fetch's reply state, so the fault sits in that
// route's behaviour, not in code this file controls; the manifest now
// rides the working route. The reply is the raw file: no envelope, no
// base64, nothing between the bytes and fridge_manifest_parse().
//
// Like image_fetch, the fetch goes a range at a time (a daemon that
// ignores Range answers 200 with the whole file, also fine), and the
// whole manifest is capped at FRIDGE_MANIFEST_MAX.

// One request's reply state, written on the Noise session task.
static struct {
    SemaphoreHandle_t lock;
    uint32_t gen;
    uint32_t live_gen;  // gen of a request whose terminal callback has
                        // not run yet (0 = none outstanding)
    char *buf;          // set only while a request is in flight
    size_t cap, len;
    int status;  // HTTP status, or a noise_ctrl_req_cb failure below 0
    bool done;
    bool complete;   // the whole reply arrived
    bool too_large;  // more than was asked for
} s_rd;

#define FRIDGE_RD_TIMEOUT_US (15LL * 1000 * 1000)
#define FRIDGE_RD_POLL_MS 20
#define FRIDGE_MANIFEST_MAX 4096  // the whole manifest, all rounds
#define FRIDGE_MANIFEST_ROUNDS 8

// Why a manifest fetch failed, carried up so the caller can say it in
// one log line: the failing round's request outcome (stream id, final
// status, whether an earlier request was still outstanding when the
// round started) and what its reply looked like (bytes seen, whole or
// not, over the cap or not).
typedef struct {
    bool transport;    // the request itself failed (vs a whole reply
                       // that turned out unusable)
    int round;         // the round that failed (1-based)
    int status;        // HTTP status, 0 = none seen, or a
                       // noise_ctrl_req_cb failure below 0
    int64_t req_id;    // stream id from noise_ctrl_req_open (0 =
                       // refused: session down or streams all busy)
    bool prev_out;     // an earlier request was still outstanding when
                       // this round started
    bool timeout;      // the round's reply never completed in time
    bool too_large;    // the reply outgrew the manifest cap
    size_t round_len;  // body bytes received in the failing round
    size_t total;      // body bytes assembled before the failing round
} fridge_manifest_diag_t;

static void fridge_rd_on_frame(void *ctx, int status, const uint8_t *data,
                               size_t len, bool end) {
    xSemaphoreTake(s_rd.lock, portMAX_DELAY);
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    // A request stops being outstanding at its terminal callback,
    // whenever it arrives — even after the waiter gave up on it, which
    // is what keeps prev_out honest across timed-out rounds.
    if (gen == s_rd.live_gen && (end || status < 0)) s_rd.live_gen = 0;
    if (gen == s_rd.gen && !s_rd.done) {
        if (status) s_rd.status = status;
        // Only a 206's body is the range, or a 200's the whole file.
        bool ok = true;
        if (len && (s_rd.status == 200 || s_rd.status == 206)) {
            if (len > s_rd.cap - s_rd.len) {
                s_rd.too_large = true;
                ok = false;
            } else {
                memcpy(s_rd.buf + s_rd.len, data, len);
                s_rd.len += len;
            }
        }
        s_rd.complete = end && status >= 0 && ok;
        s_rd.done = end || status < 0 || !ok;
    }
    xSemaphoreGive(s_rd.lock);
}

// "/fs/raw/" + path, percent-encoded but for its slashes — the URL
// image_fetch's vm_request_path() builds for the same path. Malloc'd;
// NULL on out-of-memory.
static char *fridge_raw_url(const char *path) {
    while (*path == '/') path++;
    const char *prefix = "/fs/raw/";
    size_t prefix_len = strlen(prefix);
    char *out = malloc(prefix_len + strlen(path) * 3 + 1);
    if (!out) return NULL;
    memcpy(out, prefix, prefix_len);
    char *p = out + prefix_len;
    for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
        if (isalnum(*c) || strchr("-._~/", *c)) {
            *p++ = (char)*c;
        } else {
            *p++ = '%';
            *p++ = "0123456789ABCDEF"[*c >> 4];
            *p++ = "0123456789ABCDEF"[*c & 15];
        }
    }
    *p = '\0';
    return out;
}

// One range round trip, in vm_get_range()'s shape: Range header,
// end_body at open, poll for the reply or the deadline, then drop
// anything still to come for the request. On a usable reply the bytes
// are appended (diag->total advances) and *eof says whether the file
// is over; on any failure the diag's transport/reply fields say which
// kind it was, and false comes back.
static bool fridge_rd_round(const char *url, char *content,
                            fridge_manifest_diag_t *diag, bool *eof) {
    *eof = false;
    diag->round_len = 0;
    diag->status = 0;
    diag->req_id = 0;
    diag->timeout = false;
    diag->too_large = false;
    size_t offset = diag->total;
    size_t cap = FRIDGE_MANIFEST_MAX - offset;
    char range[48];
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)offset,
             (unsigned)(offset + cap - 1));
    const char *headers[] = {"Range", range, NULL};
    xSemaphoreTake(s_rd.lock, portMAX_DELAY);
    uint32_t token = ++s_rd.gen;
    diag->prev_out = s_rd.live_gen != 0;
    s_rd.live_gen = token;  // outstanding from here until its terminal
                            // callback, even if this round gives up
    s_rd.buf = content + offset;
    s_rd.cap = cap;
    s_rd.len = 0;
    s_rd.status = 0;
    s_rd.done = s_rd.complete = s_rd.too_large = false;
    xSemaphoreGive(s_rd.lock);

    int64_t id = noise_ctrl_req_open("GET", url, headers, true,
                                     fridge_rd_on_frame,
                                     (void *)(uintptr_t)token);
    diag->req_id = id;
    if (!id) {  // refused: no request exists, nothing is outstanding
        xSemaphoreTake(s_rd.lock, portMAX_DELAY);
        if (s_rd.live_gen == token) s_rd.live_gen = 0;
        s_rd.gen++;  // drop anything still to come for this request
        s_rd.buf = NULL;
        xSemaphoreGive(s_rd.lock);
        diag->transport = true;
        return false;
    }
    int64_t deadline = esp_timer_get_time() + FRIDGE_RD_TIMEOUT_US;
    for (;;) {
        xSemaphoreTake(s_rd.lock, portMAX_DELAY);
        bool done = s_rd.done;
        xSemaphoreGive(s_rd.lock);
        if (done) break;
        if (esp_timer_get_time() >= deadline) {
            diag->timeout = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(FRIDGE_RD_POLL_MS));
    }
    xSemaphoreTake(s_rd.lock, portMAX_DELAY);
    s_rd.gen++;  // drop anything still to come for this request
    s_rd.buf = NULL;
    diag->round_len = s_rd.len;
    diag->status = s_rd.status;
    diag->too_large = s_rd.too_large;
    bool complete = s_rd.complete;
    xSemaphoreGive(s_rd.lock);
    if (!complete) noise_ctrl_req_cancel(id);

    if (diag->too_large) {  // a reply arrived, just bigger than the cap
        diag->transport = false;
        return false;
    }
    if (!complete) {
        diag->transport = true;
        return false;
    }
    if (diag->status == 416) {  // the range starts at the end: file over
        *eof = true;
        return true;
    }
    // Like vm_next_range: only a 206, or a 200 at the very start (a
    // daemon ignoring Range, sending the whole file), is usable.
    if (diag->status != 206 && !(diag->status == 200 && offset == 0)) {
        diag->transport = true;
        return false;
    }
    diag->total += diag->round_len;
    if (diag->status == 200 || diag->round_len < cap) *eof = true;
    return true;
}

// Fetches the whole file at `path`, a range a round, until a round
// says the file is over. Returns a malloc'd NUL-terminated buffer and
// its length, or NULL on any failure with the diag filled (the caller
// falls back; nothing here is fatal).
static char *fridge_fetch_vm_text(const char *path, size_t *out_len,
                                  fridge_manifest_diag_t *diag) {
    muse_boot_diag_fetch_begin();
    memset(diag, 0, sizeof(*diag));
    diag->round = 1;
    char *url = fridge_raw_url(path);
    char *content = malloc(FRIDGE_MANIFEST_MAX + 1);
    if (!url || !content) {  // out of memory: nothing was requested
        free(url);
        free(content);
        diag->transport = true;
        return NULL;
    }
    bool eof = false;
    for (int round = 1; round <= FRIDGE_MANIFEST_ROUNDS && !eof; round++) {
        diag->round = round;
        if (diag->total >= FRIDGE_MANIFEST_MAX) {
            // A full cap and still no eof: the file outgrew the cap.
            diag->transport = false;
            diag->too_large = true;
            break;
        }
        if (!fridge_rd_round(url, content, diag, &eof)) {
            free(url);
            free(content);
            return NULL;
        }
    }
    free(url);
    if (!eof) {  // whole replies throughout, just never the last one
        diag->transport = false;
        free(content);
        return NULL;
    }
    content[diag->total] = '\0';
    if (out_len) *out_len = diag->total;
    return content;
}

// Fetches and applies the view manifest. On success s_views is replaced
// (the index is clamped back into range); on any failure the current
// list is kept, and the failure is logged in one line that says which
// kind it was — the request (with its stream id, final status, and
// whether an earlier request was still outstanding), a whole reply
// that was unusable, or the manifest bytes themselves. Returns whether
// the manifest was applied.
static bool fridge_pull_refresh_manifest(void) {
    size_t len = 0;
    fridge_manifest_diag_t diag;
    char *text = fridge_fetch_vm_text(CONFIG_HOMEHUB_FRIDGE_VIEWS_PATH,
                                      &len, &diag);
    if (!text) {
        muse_boot_diag_fail(diag.transport ? "manifest_transport"
                                           : "manifest_reply");
        if (diag.transport) {
            ESP_LOGW(TAG, "view manifest fetch failed: request round %d: "
                     "status %d, req %lld, prev_outstanding %d, "
                     "timeout %d, %u B received; keeping %u view(s)",
                     diag.round, diag.status, (long long)diag.req_id,
                     diag.prev_out ? 1 : 0, diag.timeout ? 1 : 0,
                     (unsigned)diag.round_len, s_views.count);
        } else {
            ESP_LOGW(TAG, "view manifest fetch failed: reply round %d: "
                     "status %d, %u B in round, %u B total%s; "
                     "keeping %u view(s)",
                     diag.round, diag.status, (unsigned)diag.round_len,
                     (unsigned)diag.total,
                     diag.too_large ? ", over the size cap" : ", no eof",
                     s_views.count);
        }
        return false;
    }
    // A views list is ~1.3 KB: keep it off the task stack. Only the
    // pull task ever touches this scratch.
    static fridge_views_t parsed;
    bool ok = fridge_manifest_parse(text, len, &parsed);
    static fridge_manifest_meta_t meta;
    bool have_meta = ok && fridge_manifest_parse_meta(text, len, &meta);
    free(text);
    if (!ok) {
        muse_boot_diag_fail("manifest_parse");
        ESP_LOGW(TAG, "view manifest unusable: parse failed on %u B; "
                 "keeping %u view(s)", (unsigned)len, s_views.count);
        return false;
    }
    bool list_changed = parsed.count != s_views.count;
    for (unsigned i = 0; !list_changed && i < parsed.count; i++) {
        list_changed = strcmp(parsed.paths[i], s_views.paths[i]) != 0;
    }
    if (s_views_lock) xSemaphoreTake(s_views_lock, portMAX_DELAY);
    s_views = parsed;
    if (s_view_index >= s_views.count) s_view_index = 0;
    if (s_views_lock) xSemaphoreGive(s_views_lock);
    if (list_changed) {
        // A slot's index no longer names the same frame: every
        // snapshot is meaningless until refetched under the new list.
        memset(s_slot_valid, 0, sizeof(s_slot_valid));
    }
    s_last_manifest_ok_us = esp_timer_get_time();
    if (have_meta && meta.has_generated_at) {
        fridge_strip_note_manifest(meta.generated_at);
    }
    if (have_meta && meta.has_content_version) {
        snprintf(s_content_version, sizeof(s_content_version), "%s",
                 meta.content_version);
    }
    ESP_LOGI(TAG, "view manifest: %u view(s); current %u: %s", s_views.count,
             s_view_index + 1, s_views.paths[s_view_index]);
    muse_boot_diag_stage(MUSE_BOOT_STAGE_MANIFEST);
    muse_boot_diag_pull_result("ok");
    return true;
}

// ---- The pull task ---------------------------------------------------------

// The last fetch's outcome: written by fridge_pull_done on the download
// task, read by the pull task to shorten the wait after a failure.
static atomic_uint s_result_seq;
static atomic_bool s_result_ok;

// Stage 3.23: "a pull sequence is underway", mirrored by the pull task
// every pass and read by the nap logic in muse_input.c through a weak
// reference: while it holds, a nap wake window does not close and nap
// does not start, so the Wi-Fi nap never cuts a fetch (or the manifest
// / prefetch chain around it) mid-flight — the failure behind the
// 2026-12-08 evening's 77-minute-stale frame, where two ~80 s wake
// windows each restarted the pull and finished nothing. The input
// side caps the hold (NAP_PULL_HOLD_MAX_MS), so a stuck pull cannot
// pin the radio on.
static atomic_bool s_pull_busy;

bool muse_fridge_pull_busy(void) {
    return atomic_load(&s_pull_busy);
}

static void fridge_pull_done(const image_fetch_result_t *r, void *user) {
    (void)user;
    /* Stage 3.23: wait-point trail — a fetch returned, whatever its
     * outcome (see muse_boot_diag.h). */
    muse_boot_diag_wait(MUSE_BOOT_WAIT_FETCH_RETURNED);
    if (r->ok) {
        // Publish what is now on the panel before the sequence bump
        // below makes the outcome visible to the pull task. A held
        // prefetch fetch was never presented, so it publishes
        // nothing: the panel still shows the older drawn state.
        if (s_pending_presented) {
            s_drawn_index = s_pending_index;
            snprintf(s_drawn_version, sizeof(s_drawn_version), "%s",
                     s_pending_version);
            s_drawn_valid = true;
        }
        ESP_LOGI(TAG, "frame drawn: %s %dx%d (1/%d), %u bytes in %d ms",
                 r->format, r->width, r->height, r->scale,
                 (unsigned)r->bytes, r->ms);
        muse_boot_diag_stage(MUSE_BOOT_STAGE_FRAME_FETCHED);
        muse_boot_diag_pull_result("ok");
    } else {
        ESP_LOGW(TAG, "frame fetch failed: %s: %s",
                 r->code ? r->code : "error",
                 r->message ? r->message : "unknown");
        muse_boot_diag_fail(r->code ? r->code : "frame_fetch");
        /* No present follows a failed fetch: the quiet window must
         * not leak into whatever presents next. */
        muse_eink_fridge_quiet_arm(false);
    }
    atomic_store(&s_result_ok, r->ok);
    atomic_fetch_add(&s_result_seq, 1);
}

// The first slot the prefetch chain should fetch: the current view
// first, then the rest in list order. A slot is stale when it holds
// no snapshot or its snapshot predates the manifest's current
// content_version. -1 when every slot is fresh (or no version is
// known, in which case the cache is not in play at all).
static int fridge_pull_first_stale(void) {
    if (!s_content_version[0]) return -1;
    unsigned count = s_views.count;
    for (unsigned k = 0; k < count; k++) {
        unsigned i = k == 0 ? s_view_index
                            : (k <= s_view_index ? k - 1 : k);
        if (!s_slot_valid[i]
            || strcmp(s_slot_version[i], s_content_version) != 0) {
            return (int)i;
        }
    }
    return -1;
}

static void fridge_pull_task(void *arg) {
    (void)arg;
    s_pull_task = xTaskGetCurrentTaskHandle();
    const int64_t interval_us =
        (int64_t)CONFIG_HOMEHUB_FRIDGE_FRAME_PULL_INTERVAL_MIN * 60 * 1000000LL;
    int64_t next_us = 0;          // earliest time the next attempt may start
    int64_t last_attempt_us = 0;  // when the last attempt started (0 = none)
    unsigned seen_seq = atomic_load(&s_result_seq);
    bool boot_pending = true;   // the post-boot pull has not started yet
    bool retry_pending = false; // the last fetch failed: retry after the delay
    bool was_connected = false;
    bool manifest_pending = true;  // fetch before the first pull
    int64_t manifest_retry_us = 0; // a failed manifest fetch retries then
    bool manifest_loaded = false;  // a manifest applied at least once;
                                   // until then, retries stay on the
                                   // short delay (see the manifest block)
    bool view_dirty = false;       // the index changed and is not drawn yet
    bool refresh_want = false;     // a server push asked for a refresh
                                   // of the current view (stage 3.9)
    bool fetch_busy = false;       // a fetch started by this task is
                                   // still in flight (stage 3.13)
    bool prefetch_armed = false;   // the chain below is filling stale
                                   // cache slots (stage 3.13)
    bool strip_started = false;    // the sidebar task has been started
    const int64_t boot_us = esp_timer_get_time();  // ~task start
    // This task's snapshot of what a pull last put on the panel,
    // refreshed when a fetch outcome is processed (see s_drawn_*).
    unsigned drawn_index = 0;
    char drawn_version[24] = "";
    bool drawn_valid = false;
    ESP_LOGI(TAG, "frame pull on: %s every %d min",
             CONFIG_HOMEHUB_FRIDGE_FRAME_PATH,
             CONFIG_HOMEHUB_FRIDGE_FRAME_PULL_INTERVAL_MIN);
    for (;;) {
        int64_t now = esp_timer_get_time();
        bool connected = config_setup_complete() && noise_ctrl_is_connected();
        /* Stage 3.22: pull-task heartbeat and the session-up stage
         * for the boot forensics (see muse_boot_diag.h). */
        muse_boot_diag_pull_beat();
        if (connected) {
            muse_boot_diag_stage(MUSE_BOOT_STAGE_SESSION_UP);
        }
        // Retry delays for this pass: the quiet boot delay until the
        // first frame is drawn, the steady-state values afterwards.
        // The manifest delay is the pre-3.3 fast one; it is only
        // consumed before the first manifest has loaded (see the
        // manifest block), whose fetch is a small daemon request that
        // does not touch the image allocation gate.
        const int64_t fail_retry_us =
            drawn_valid ? FRIDGE_PULL_RETRY_US : FRIDGE_BOOT_RETRY_US;
        const int64_t manifest_retry_delay_us =
            FRIDGE_MANIFEST_RETRY_FAST_US;

        // A finished fetch that failed shortens the wait for the next one.
        unsigned seq = atomic_load(&s_result_seq);
        if (seq != seen_seq) {
            // The completion callback published the drawn state before
            // bumping the sequence; copy it before marking it seen.
            drawn_index = s_drawn_index;
            snprintf(drawn_version, sizeof(drawn_version), "%s",
                     s_drawn_version);
            drawn_valid = s_drawn_valid;
            seen_seq = seq;
            fetch_busy = false;
            if (atomic_load(&s_result_ok)) {
                // Stage 3.13: snapshot whatever the fetch drew
                // (presented) or dithered (held) under the version
                // it was fetched with, so a later tilt can show it
                // without a fetch.
                if (s_content_version[0]
                    && s_pending_index < s_views.count
                    && muse_eink_fridge_cache_store(s_pending_index)) {
                    snprintf(s_slot_version[s_pending_index],
                             sizeof(s_slot_version[s_pending_index]),
                             "%s", s_pending_version);
                    s_slot_valid[s_pending_index] = true;
                }
            } else {
                // A failed fetch stops the prefetch where it stands
                // and never leaves the hold on; the retry schedule
                // re-arms it with the next want.
                prefetch_armed = false;
                muse_eink_fridge_hold(false);
                if (last_attempt_us) {
                    retry_pending = true;
                    if (next_us > last_attempt_us + fail_retry_us) {
                        next_us = last_attempt_us + fail_retry_us;
                    }
                }
            }
        }

        // Stage 3.5: the sidebar starts only once the first frame is
        // on the panel, or after the fallback delay. Stage 3 started
        // it at app bring-up, and its stack + SNTP + 5 s compose /
        // window-service activity changed the boot heap layout enough
        // that the image fetch's allocation gate (a ~15 KB contiguous
        // block) stayed out of reach for minutes (A/B, 2026-11-19:
        // stage 2.1 drew in under 20 s; stages 3.1/3.3/3.4 all sat on
        // the setup screen for 3–10 minutes). The first frame is what
        // the boot window is for; the sidebar follows it.
        if (!strip_started
            && (drawn_valid || now - boot_us >= FRIDGE_STRIP_DEFER_US)) {
            strip_started = fridge_strip_start();
        }

        // Stage 3.9: a server push of a view's frame arrives here as a
        // refresh request — re-read the manifest (its content_version
        // and generated_at moved) and re-draw the current view, so the
        // panel keeps showing the view the user is on, refreshed,
        // instead of the pushed view's frame.
        if (atomic_exchange(&s_refresh_pending, false)) {
            manifest_pending = true;
            refresh_want = true;
        }

        // The manifest: at boot, on every session return, and on the
        // retry delay after a failed fetch. It is fetched before any
        // pull in the same pass, so a pull never draws a list the
        // renderer has already replaced. The retry delay is the short
        // one until a manifest has loaded once: the boot fetch races
        // session setup, and a gadget still on the fallback list must
        // not wait out the 5-minute delay (or a session return) to
        // pick the real views up.
        bool manifest_tried = false;  // a fetch ran in this pass
        if (connected && !was_connected) manifest_pending = true;
        // Stage 3: re-read the manifest on the pull cadence even in a
        // steady session, so generated_at (the sidebar's staleness
        // input) and content_version (the skip below) stay current.
        // The retry schedule, when one is running, takes precedence.
        if (connected && manifest_loaded && !manifest_pending
            && !manifest_retry_us && s_last_manifest_ok_us
            && now - s_last_manifest_ok_us >= interval_us) {
            manifest_pending = true;
        }
        if (connected && !manifest_pending && manifest_retry_us
            && now >= manifest_retry_us) {
            manifest_pending = true;
            manifest_retry_us = 0;
        }
        if (connected && manifest_pending) {
            manifest_pending = false;
            manifest_tried = true;
            if (fridge_pull_refresh_manifest()) {
                manifest_loaded = true;
                manifest_retry_us = 0;
            } else if (!manifest_loaded) {
                manifest_retry_us = now + manifest_retry_delay_us;
            } else {
                manifest_retry_us = now + fail_retry_us;
            }
        }

        // Rocker steps: apply them all, one wrap-around step at a time.
        int steps = atomic_exchange(&s_step_pending, 0);
        if (steps) {
            unsigned before = s_view_index;
            if (steps > 64) steps = 64;
            if (steps < -64) steps = -64;
            while (steps > 0) {
                s_view_index = fridge_views_next(s_view_index, s_views.count);
                steps--;
            }
            while (steps < 0) {
                s_view_index = fridge_views_prev(s_view_index, s_views.count);
                steps++;
            }
            if (s_view_index != before) {
                // Stage 3.13: a fresh snapshot switches at once —
                // no fetch, no wait. The manifest is re-read in the
                // background (manifest_pending); if its version has
                // moved, the slots go stale and the chain refetches
                // and redraws the view the user is on.
                if (s_content_version[0]
                    && s_slot_valid[s_view_index]
                    && strcmp(s_slot_version[s_view_index],
                              s_content_version) == 0
                    && muse_eink_fridge_cache_show(s_view_index)) {
                    drawn_index = s_view_index;
                    snprintf(drawn_version, sizeof(drawn_version),
                             "%s", s_content_version);
                    drawn_valid = true;
                    manifest_pending = true;
                } else {
                    view_dirty = true;
                }
                ESP_LOGI(TAG, "view %u/%u: %s", s_view_index + 1,
                         s_views.count, s_views.paths[s_view_index]);
            }
        }

        bool want = false;
        bool periodic = false;  // the want is the plain interval pull
        if (connected) {
            if (view_dirty || refresh_want) {
                want = true;  // a tilt pulls the new view at once; a
                              // push refreshes the current one
            } else if (now >= next_us) {
                if (boot_pending || retry_pending) {
                    want = true;
                } else if (!was_connected
                           && now - last_attempt_us >= FRIDGE_PULL_RECONNECT_MIN_US) {
                    want = true;  // the session came back after a real absence
                } else if (now - last_attempt_us >= interval_us) {
                    want = true;  // periodic
                    periodic = true;
                }
            }
        }
        if (want && periodic && drawn_valid && drawn_index == s_view_index
            && s_content_version[0]
            && strcmp(drawn_version, s_content_version) == 0
            && now - s_last_manifest_ok_us < interval_us) {
            // The manifest (re-read in this pass or a recent one) says
            // the frames' bytes are the ones this view already shows:
            // a re-render changed nothing, or none happened. Skip the
            // fetch and the panel refresh; the schedule advances as
            // if a pull had run. Only the plain periodic pull skips —
            // boot, retry, reconnect and rocker pulls always draw.
            ESP_LOGI(TAG, "frame pull skipped: content %s unchanged",
                     s_content_version);
            last_attempt_us = now;
            next_us = now + interval_us;
            want = false;
        }
        if (want && s_content_version[0]) {
            // Stage 3.13: with a version to tag snapshots by, a want
            // is served by the prefetch chain, not a lone fetch: it
            // fills the current view first and the rest behind it,
            // so the next tilt is instant too. The chain driver
            // below runs it; the schedule advances as if a pull had
            // started.
            prefetch_armed = true;
            boot_pending = false;
            retry_pending = false;
            refresh_want = false;
            view_dirty = false;
            want = false;
            last_attempt_us = now;
            next_us = now + interval_us;
        }
        if (want) {
            // Still on the fallback list: try the manifest once more
            // before a scheduled pull draws, so the frame comes from
            // the real list the moment one is reachable. Rocker pulls
            // (view_dirty) draw at once, and a pass that already ran a
            // fetch does not run a second one.
            if (!manifest_loaded && !view_dirty && !manifest_tried) {
                if (fridge_pull_refresh_manifest()) {
                    manifest_loaded = true;
                    manifest_retry_us = 0;
                } else {
                    manifest_retry_us = now + manifest_retry_delay_us;
                }
            }
            const char *code = NULL, *message = NULL;
            muse_boot_diag_fetch_begin();
            /* This fetch is presented on completion: arm the RF
             * quiet window for its present (stage 3.23). */
            muse_eink_fridge_quiet_arm(true);
            bool started = image_fetch_start_vm(
                s_views.paths[s_view_index], IMAGE_FETCH_DEFAULT_ROW,
                fridge_pull_done, NULL, &code, &message);
            last_attempt_us = now;
            retry_pending = false;
            if (started) {
                boot_pending = false;
                view_dirty = false;
                refresh_want = false;
                fetch_busy = true;
                s_pending_index = s_view_index;
                s_pending_presented = true;
                snprintf(s_pending_version, sizeof(s_pending_version),
                         "%s", s_content_version);
                next_us = now + interval_us;
                ESP_LOGI(TAG, "frame pull started");
            } else {
                // The fetch could not start. "busy" (another download
                // is running — a server push, or a fetch still in
                // flight) clears in seconds: retry almost at once,
                // whatever asked for this pull, so a rocker step that
                // met it is not stranded for the failure delay. Any
                // other refusal (low memory is the realistic one)
                // keeps the current screen and retries after the
                // failure delay; a rocker step that met it retries on
                // that same delay (like a failed fetch), not a whole
                // interval later.
                bool busy = code && strcmp(code, "busy") == 0;
                if (view_dirty || refresh_want || busy) retry_pending = true;
                view_dirty = false;
                refresh_want = false;
                muse_eink_fridge_quiet_arm(false);  // nothing started
                ESP_LOGW(TAG, "frame pull not started: %s: %s",
                         code ? code : "error",
                         message ? message : "unknown");
                next_us = now + (busy ? FRIDGE_BUSY_RETRY_US
                                      : fail_retry_us);
            }
        }
        // Stage 3.13 prefetch chain: while armed and no fetch is in
        // flight, fetch the first stale slot (the current view
        // first). A fetch the panel needs now — the current view,
        // not yet drawn at this version — is presented; the rest are
        // held: dithered and snapshotted, never shown.
        if (prefetch_armed && !fetch_busy && connected) {
            int slot = fridge_pull_first_stale();
            if (slot < 0) {
                prefetch_armed = false;
                muse_eink_fridge_hold(false);
            } else {
                bool present_it = slot == (int)s_view_index
                    && !(drawn_valid && drawn_index == s_view_index
                         && strcmp(drawn_version, s_content_version)
                                == 0);
                muse_eink_fridge_hold(!present_it);
                s_pending_index = (unsigned)slot;
                s_pending_presented = present_it;
                snprintf(s_pending_version, sizeof(s_pending_version),
                         "%s", s_content_version);
                const char *code = NULL, *message = NULL;
                muse_boot_diag_fetch_begin();
                /* Only the presented fetch of the chain arms the
                 * quiet window; held fetches never present. */
                muse_eink_fridge_quiet_arm(present_it);
                bool started = image_fetch_start_vm(
                    s_views.paths[slot], IMAGE_FETCH_DEFAULT_ROW,
                    fridge_pull_done, NULL, &code, &message);
                last_attempt_us = now;
                if (started) {
                    fetch_busy = true;
                    next_us = now + interval_us;
                    ESP_LOGI(TAG, "prefetch %d/%u: %s%s", slot + 1,
                             s_views.count, s_views.paths[slot],
                             present_it ? " (presented)" : "");
                } else {
                    bool busy = code && strcmp(code, "busy") == 0;
                    muse_eink_fridge_quiet_arm(false);
                    muse_eink_fridge_hold(false);
                    prefetch_armed = false;
                    retry_pending = true;
                    next_us = now + (busy ? FRIDGE_BUSY_RETRY_US
                                          : fail_retry_us);
                    ESP_LOGW(TAG, "prefetch not started: %s: %s",
                             code ? code : "error",
                             message ? message : "unknown");
                }
            }
        }
        was_connected = connected;
        // Stage 3.23: publish the nap-hold mirror for this pass. A
        // pending retry counts as underway: closing the window in
        // front of it would just defer the same fetch to the next
        // window; the input side's cap bounds the cost.
        atomic_store(&s_pull_busy, fetch_busy || prefetch_armed
                     || manifest_pending || manifest_retry_us != 0
                     || view_dirty || refresh_want || boot_pending
                     || retry_pending);
        // The poll is the schedule's heartbeat; a rocker step notifies
        // the task so a tilt does not wait it out.
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(FRIDGE_PULL_POLL_MS));
    }
}

void fridge_pull_start(void) {
    muse_boot_diag_pull_started();
    // A fridge appliance has nobody browsing its Settings screens:
    // pin the auto-sleep the user picked (FRIDGE_SLEEP_S) so the
    // NVS-backed setting cannot drift from the value the power
    // budget assumes. The setter persists to NVS, so write only
    // when the value differs.
    if (muse_settings_sleep_s() != FRIDGE_SLEEP_S) {
        muse_settings_set_sleep_s(FRIDGE_SLEEP_S);
    }
    s_rd.lock = xSemaphoreCreateMutex();
    s_views_lock = xSemaphoreCreateMutex();
    if (!s_rd.lock || !s_views_lock) {
        ESP_LOGW(TAG, "frame pull not started: no memory for the read lock");
        return;
    }
    // 6 KB, up from the original 4 KB: the manifest path adds the fetch
    // and the view parser below this task's own frames.
    if (xTaskCreate(fridge_pull_task, "fridge_pull", 6144, NULL, 4, NULL)
        != pdPASS) {
        ESP_LOGW(TAG, "frame pull task failed to start");
    }
}

#endif  // CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
