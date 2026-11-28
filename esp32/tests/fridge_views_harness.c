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

// Drives fridge_views.c: the view-manifest parser must take the
// renderer's manifest exactly, shrug off formatting and extra keys,
// cap the list, and refuse anything malformed without touching the
// caller's list. The wrap stepping and the base64 decoder (for the
// /fs/read envelope) are covered alongside.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fridge_views.h"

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

static bool parse(const char *text, fridge_views_t *out) {
    return fridge_manifest_parse(text, strlen(text), out);
}

static void test_production_shape(void) {
    // The manifest the renderer publishes for the first three views.
    const char *m =
        "{\"views\": ["
        "\"workspace/fridge-display/agent/renderer/schemes/scheme_c_frame.jpg\", "
        "\"workspace/fridge-display/agent/renderer/schemes/scheme_urgent_frame.jpg\", "
        "\"workspace/fridge-display/agent/renderer/schemes/scheme_restock_frame.jpg\""
        "]}";
    fridge_views_t v;
    CHECK(parse(m, &v));
    CHECK(v.count == 3);
    CHECK(strcmp(v.paths[0],
                 "workspace/fridge-display/agent/renderer/schemes/scheme_c_frame.jpg") == 0);
    CHECK(strcmp(v.paths[1],
                 "workspace/fridge-display/agent/renderer/schemes/scheme_urgent_frame.jpg") == 0);
    CHECK(strcmp(v.paths[2],
                 "workspace/fridge-display/agent/renderer/schemes/scheme_restock_frame.jpg") == 0);
}

static void test_formatting_and_extra_keys(void) {
    const char *m =
        "{\n"
        "  \"generated\": \"2026-11-17T22:00:00\",\n"
        "  \"views\": [\n"
        "    \"a/one.jpg\",\n"
        "    \"b/two.jpg\"\n"
        "  ],\n"
        "  \"version\": 3\n"
        "}\n";
    fridge_views_t v;
    CHECK(parse(m, &v));
    CHECK(v.count == 2);
    CHECK(strcmp(v.paths[0], "a/one.jpg") == 0);
    CHECK(strcmp(v.paths[1], "b/two.jpg") == 0);

    // A "views" string that is a value, not the key, must not mislead.
    const char *decoy = "{\"note\": \"views\", \"views\": [\"x.jpg\"]}";
    CHECK(parse(decoy, &v));
    CHECK(v.count == 1);
    CHECK(strcmp(v.paths[0], "x.jpg") == 0);
}

static void test_escapes(void) {
    fridge_views_t v;
    CHECK(parse("{\"views\": [\"a\\\"b.jpg\", \"c\\\\d.jpg\", \"e\\/f.jpg\"]}", &v));
    CHECK(v.count == 3);
    CHECK(strcmp(v.paths[0], "a\"b.jpg") == 0);
    CHECK(strcmp(v.paths[1], "c\\d.jpg") == 0);
    CHECK(strcmp(v.paths[2], "e/f.jpg") == 0);
    // A bad escape is malformed, not a guess.
    CHECK(!parse("{\"views\": [\"a\\qb.jpg\"]}", &v));
}

static void test_cap(void) {
    char m[1024];
    int n = snprintf(m, sizeof(m), "{\"views\": [");
    for (int i = 0; i < 12; i++) {
        n += snprintf(m + n, sizeof(m) - (size_t)n, "%s\"v%d.jpg\"",
                      i ? ", " : "", i);
    }
    snprintf(m + n, sizeof(m) - (size_t)n, "]}");
    fridge_views_t v;
    CHECK(parse(m, &v));
    CHECK(v.count == FRIDGE_VIEWS_MAX);
    CHECK(strcmp(v.paths[0], "v0.jpg") == 0);
    CHECK(strcmp(v.paths[FRIDGE_VIEWS_MAX - 1], "v7.jpg") == 0);
}

static void test_malformed(void) {
    fridge_views_t v;
    memset(&v, 0xA5, sizeof(v));
    fridge_views_t before = v;
    const char *bad[] = {
        "",
        "{}",
        "{\"view\": [\"a.jpg\"]}",
        "{\"views\": []}",
        "{\"views\": [\"a.jpg\"}",
        "{\"views\": [\"a.jpg\",]}",
        "{\"views\": [\"a.jpg\" 42]}",
        "{\"views\": [42]}",
        "{\"views\": [\"\"]}",
        "{\"views\": \"a.jpg\"}",
        "{\"views\": [\"unterminated]}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!parse(bad[i], &v));
        // A failed parse leaves the caller's list untouched.
        CHECK(memcmp(&v, &before, sizeof(v)) == 0);
    }
    // A path that does not fit is a failure, not a truncation.
    char m[512];
    int n = snprintf(m, sizeof(m), "{\"views\": [\"");
    memset(m + n, 'x', 200);
    snprintf(m + n + 200, sizeof(m) - (size_t)n - 200, "\"]}");
    CHECK(!parse(m, &v));
    CHECK(memcmp(&v, &before, sizeof(v)) == 0);
    // NULL arguments fail cleanly.
    CHECK(!fridge_manifest_parse(NULL, 3, &v));
    CHECK(!fridge_manifest_parse("{}", 2, NULL));
}

static void test_wrap(void) {
    CHECK(fridge_views_next(0, 3) == 1);
    CHECK(fridge_views_next(2, 3) == 0);
    CHECK(fridge_views_prev(0, 3) == 2);
    CHECK(fridge_views_prev(2, 3) == 1);
    CHECK(fridge_views_next(0, 1) == 0);
    CHECK(fridge_views_prev(0, 1) == 0);
    // A stale index from a longer list is normalised, never escapes.
    CHECK(fridge_views_next(7, 3) == 2);
    CHECK(fridge_views_prev(7, 3) == 0);
    CHECK(fridge_views_next(5, 0) == 0);
    CHECK(fridge_views_prev(5, 0) == 0);
}

static void test_find(void) {
    fridge_views_t v;
    memset(&v, 0, sizeof(v));
    v.count = 3;
    snprintf(v.paths[0], sizeof(v.paths[0]), "a/first.jpg");
    snprintf(v.paths[1], sizeof(v.paths[1]), "a/second.jpg");
    snprintf(v.paths[2], sizeof(v.paths[2]), "a/third.jpg");
    CHECK(fridge_views_find(&v, "a/first.jpg") == 0);
    CHECK(fridge_views_find(&v, "a/second.jpg") == 1);
    CHECK(fridge_views_find(&v, "a/third.jpg") == 2);
    CHECK(fridge_views_find(&v, "a/other.jpg") == -1);
    CHECK(fridge_views_find(&v, "a/first.jpgx") == -1);
    CHECK(fridge_views_find(&v, "") == -1);
    CHECK(fridge_views_find(&v, NULL) == -1);
    CHECK(fridge_views_find(NULL, "a/first.jpg") == -1);
    v.count = 0;
    CHECK(fridge_views_find(&v, "a/first.jpg") == -1);
}

static void test_base64(void) {
    uint8_t out[64];
    CHECK(fridge_base64_decode("aGVsbG8=", 8, out, sizeof(out)) == 5);
    CHECK(memcmp(out, "hello", 5) == 0);
    CHECK(fridge_base64_decode("aGVsbG8", 7, out, sizeof(out)) == 5);
    CHECK(fridge_base64_decode("YQ==", 4, out, sizeof(out)) == 1 && out[0] == 'a');
    CHECK(fridge_base64_decode("YWI=", 4, out, sizeof(out)) == 2);
    CHECK(fridge_base64_decode("YWJj", 4, out, sizeof(out)) == 3);
    CHECK(fridge_base64_decode("", 0, out, sizeof(out)) == 0);
    // Whitespace is ignored; the manifest JSON round-trips.
    const char *m = "{\"views\":[\"a.jpg\"]}";
    CHECK(strlen(m) == 19);
    CHECK(fridge_base64_decode("eyJ2aWV3cyI6WyJhLmpwZyJdfQ==", 28, out,
                               sizeof(out)) == 19);
    CHECK(memcmp(out, m, 19) == 0);
    CHECK(fridge_base64_decode("aGVs bG8=\n", 10, out, sizeof(out)) == 5);
    // Invalid input and overflow are errors, never partial writes counted.
    CHECK(fridge_base64_decode("aGVsbG8!", 8, out, sizeof(out)) == -1);
    CHECK(fridge_base64_decode("YQ==YQ==", 8, out, sizeof(out)) == -1);
    CHECK(fridge_base64_decode("YWJj", 4, out, 3) == 3);
    CHECK(fridge_base64_decode("YWJj", 4, out, 2) == -1);
    CHECK(fridge_base64_decode(NULL, 0, out, sizeof(out)) == -1);
}

static bool parse_meta(const char *text, fridge_manifest_meta_t *out) {
    return fridge_manifest_parse_meta(text, strlen(text), out);
}

static void test_meta(void) {
    // The stage-3 production shape: views plus both metadata fields.
    const char *m =
        "{\"views\": [\"a.jpg\"], \"generated_at\": 1795025853, "
        "\"content_version\": \"ec5b9d56f6f59026\"}";
    fridge_manifest_meta_t meta;
    CHECK(parse_meta(m, &meta));
    CHECK(meta.has_generated_at);
    CHECK(meta.generated_at == 1795025853LL);
    CHECK(meta.has_content_version);
    CHECK(strcmp(meta.content_version, "ec5b9d56f6f59026") == 0);

    // Key order and whitespace do not matter; extra keys are skipped.
    const char *m2 =
        "{ \"content_version\" : \"abc123\" , \"other\": [1, 2], "
        "\"generated_at\" : 42 }";
    CHECK(parse_meta(m2, &meta));
    CHECK(meta.has_generated_at && meta.generated_at == 42);
    CHECK(meta.has_content_version);
    CHECK(strcmp(meta.content_version, "abc123") == 0);

    // A pre-stage-3 manifest has neither field: not an error, just
    // both flags false and a false return.
    const char *m3 = "{\"views\": [\"a.jpg\"]}";
    CHECK(!parse_meta(m3, &meta));
    CHECK(!meta.has_generated_at && !meta.has_content_version);

    // Only one field present: the other stays unset.
    const char *m4 = "{\"generated_at\": 1000}";
    CHECK(parse_meta(m4, &meta));
    CHECK(meta.has_generated_at && meta.generated_at == 1000);
    CHECK(!meta.has_content_version);

    // Malformed values are dropped, not guessed: a quoted epoch, a
    // zero epoch, an empty version, an over-long version.
    const char *m5 = "{\"generated_at\": \"1795025853\"}";
    CHECK(!parse_meta(m5, &meta));
    CHECK(!meta.has_generated_at);
    const char *m6 = "{\"generated_at\": 0}";
    CHECK(!parse_meta(m6, &meta));
    CHECK(!meta.has_generated_at);
    const char *m7 = "{\"content_version\": \"\"}";
    CHECK(!parse_meta(m7, &meta));
    CHECK(!meta.has_content_version);
    const char *m8 =
        "{\"content_version\": \"012345678901234567890123456789\"}";
    CHECK(!parse_meta(m8, &meta));
    CHECK(!meta.has_content_version);

    // A key name inside a string value is not a key.
    const char *m9 =
        "{\"note\": \"generated_at\\\": 5\", \"generated_at\": 77}";
    CHECK(parse_meta(m9, &meta));
    CHECK(meta.has_generated_at && meta.generated_at == 77);

    // Huge epochs saturate instead of overflowing.
    const char *m10 = "{\"generated_at\": 99999999999999999999999}";
    CHECK(parse_meta(m10, &meta));
    CHECK(meta.has_generated_at && meta.generated_at > 1795025853LL);

    CHECK(!fridge_manifest_parse_meta(NULL, 0, &meta));
    CHECK(!fridge_manifest_parse_meta(m, strlen(m), NULL));
}

int main(void) {
    test_meta();
    test_production_shape();
    test_formatting_and_extra_keys();
    test_escapes();
    test_cap();
    test_malformed();
    test_wrap();
    test_find();
    test_base64();
    printf("fridge_views_harness: %d checks passed\n", s_checks);
    return 0;
}
