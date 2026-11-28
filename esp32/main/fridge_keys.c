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

// Rocker observer for the fridge display: the board's three-way rocker
// tilts up on GPIO4 and down on GPIO6 (the press-in, GPIO5/OK, is NOT
// read here — it stays reserved for push-to-talk, and the pairing
// confirm it also serves is none of this task's business).
//
// This is a second, read-only reader of lines the Muse input task
// already owns: the pins are configured (input + pull-up) by the board
// file's muse_gpio_button_init, the levels are only ever sampled with
// gpio_get_level, and nothing here touches the pins' interrupt or
// wakeup configuration — muse_gpio_buttons_wait() arms those from the
// input task, and a second writer would corrupt its wake state. (The
// Home Link button task double-reads GPIO0 the same way.) Gesture
// decoding is the pure state machine in fridge_keys_logic.c; one tilt
// steps the view via fridge_pull_step_view().
//
// Polling, not interrupts, and deliberately so (see above) — but the
// poll backs off so it cannot defeat light sleep once power management
// is on: 40 ms while the UI is awake or a tilt was just seen, 250 ms
// while the UI is asleep and the rocker is quiet. The task blocks in
// vTaskDelay between samples, so under tickless idle the chip still
// light-sleeps between polls; and the e-ink UI's own asleep poll
// (200 ms) remains the tighter residency ceiling anyway. A tilt during
// the backed-off phase also wakes the Muse input task through its own
// button wait, which wakes the UI — and with it this task's fast poll —
// so a deliberate tilt is not left waiting on the slow cadence: worst
// case it is sampled within 250 ms and debounced from there.

#include "fridge_keys.h"

#include "sdkconfig.h"

#if CONFIG_HOMEHUB_FRIDGE_FRAME_PULL

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "fridge_keys_logic.h"
#include "fridge_pull.h"

#if CONFIG_MUSE_ENABLED
#include "muse_state.h"
#endif

static const char *TAG = "link.fridge";

// The rocker lines, as wired in the board file
// (boards/board_waveshare_s3_epaper_397.c). Active-low.
#define FRIDGE_KEY_UP_GPIO GPIO_NUM_4
#define FRIDGE_KEY_DOWN_GPIO GPIO_NUM_6

#define FRIDGE_KEYS_POLL_FAST_MS 40
#define FRIDGE_KEYS_POLL_SLOW_MS 250
// Raw activity (or a step) keeps the fast poll for this long.
#define FRIDGE_KEYS_ACTIVE_WINDOW_MS 2000

static bool fridge_keys_ui_asleep(void) {
#if CONFIG_MUSE_ENABLED
    return muse_state_asleep();
#else
    return true;
#endif
}

static void fridge_keys_task(void *arg) {
    (void)arg;
    fridge_keys_decoder_t decoder;
    fridge_keys_decoder_init(&decoder);
    bool last_up = false, last_down = false;
    int64_t last_activity_ms = 0;
    ESP_LOGI(TAG, "rocker on: up GPIO%d = next view, down GPIO%d = previous view",
             (int)FRIDGE_KEY_UP_GPIO, (int)FRIDGE_KEY_DOWN_GPIO);
    for (;;) {
        bool up = gpio_get_level(FRIDGE_KEY_UP_GPIO) == 0;
        bool down = gpio_get_level(FRIDGE_KEY_DOWN_GPIO) == 0;
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (up != last_up || down != last_down) {
            last_up = up;
            last_down = down;
            last_activity_ms = now_ms;
        }
        fridge_key_event_t ev =
            fridge_keys_decoder_sample(&decoder, up, down, now_ms);
        if (ev != FRIDGE_KEY_EVENT_NONE) {
            last_activity_ms = now_ms;
            int step = ev == FRIDGE_KEY_EVENT_NEXT ? 1 : -1;
            ESP_LOGI(TAG, "rocker %s: step view %+d",
                     step > 0 ? "up" : "down", step);
            fridge_pull_step_view(step);
        }
        bool fast = !fridge_keys_ui_asleep()
                    || now_ms - last_activity_ms < FRIDGE_KEYS_ACTIVE_WINDOW_MS;
        vTaskDelay(pdMS_TO_TICKS(fast ? FRIDGE_KEYS_POLL_FAST_MS
                                      : FRIDGE_KEYS_POLL_SLOW_MS));
    }
}

void fridge_keys_start(void) {
    if (xTaskCreate(fridge_keys_task, "fridge_keys", 3072, NULL, 4, NULL)
        != pdPASS) {
        ESP_LOGW(TAG, "rocker task failed to start");
    }
}

#endif  // CONFIG_HOMEHUB_FRIDGE_FRAME_PULL
