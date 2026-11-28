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

// Pure manifest parsing and view stepping for fridge_pull (see
// fridge_views.h). Deliberately a hand-rolled scanner for the one fixed
// shape {"views": ["...", ...]} instead of a JSON library: the input is
// a file the user's own renderer wrote, the failure mode on anything
// unexpected is a clean "keep the built-in view", and keeping this file
// free of dependencies is what lets the host tests compile it as-is.

#include "fridge_views.h"

#include <string.h>

typedef struct {
    const char *p;
    const char *end;
} scan_t;

static void scan_ws(scan_t *s) {
    while (s->p < s->end) {
        char c = *s->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        s->p++;
    }
}

static bool scan_take(scan_t *s, char want) {
    scan_ws(s);
    if (s->p < s->end && *s->p == want) {
        s->p++;
        return true;
    }
    return false;
}

// Parses one JSON string at the cursor (after whitespace). With `out`
// NULL the string is only validated and skipped. Escapes are decoded;
// \u is accepted for the ASCII range only — a VM path needs nothing
// more, and anything fancier is a parse failure, not a guess.
static bool scan_string(scan_t *s, char *out, size_t cap, size_t *out_len) {
    scan_ws(s);
    if (s->p >= s->end || *s->p != '"') return false;
    s->p++;
    size_t n = 0;
    for (;;) {
        if (s->p >= s->end) return false;
        unsigned char c = (unsigned char)*s->p++;
        if (c == '"') break;
        if (c < 0x20) return false;  // raw control characters are not JSON
        if (c == '\\') {
            if (s->p >= s->end) return false;
            char e = *s->p++;
            switch (e) {
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'u': {
                    if (s->end - s->p < 4) return false;
                    unsigned v = 0;
                    for (int i = 0; i < 4; i++) {
                        char h = *s->p++;
                        v <<= 4;
                        if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    if (v == 0 || v > 0x7F) return false;
                    c = (unsigned char)v;
                    break;
                }
                default: return false;
            }
        }
        if (out) {
            if (n + 1 >= cap) return false;  // no room for this char + NUL
            out[n] = (char)c;
        }
        n++;
    }
    if (out) out[n] = '\0';
    if (out_len) *out_len = n;
    return true;
}

bool fridge_manifest_parse(const char *data, size_t len, fridge_views_t *out) {
    if (!data || !out) return false;
    scan_t s = {data, data + len};

    // Find the "views" key: scan string tokens until one matches and is
    // followed by ':', so other keys (and any strings inside them)
    // before it are skipped. Bounded: a manifest is a few hundred bytes,
    // and every iteration consumes at least the quotes of one string.
    bool found = false;
    while (s.p < s.end && !found) {
        scan_ws(&s);
        if (s.p >= s.end) break;
        if (*s.p != '"') {
            s.p++;
            continue;
        }
        char key[8];
        size_t klen = 0;
        scan_t probe = s;
        if (!scan_string(&probe, key, sizeof(key), &klen)) {
            // A string too long to be the key, or malformed: skip it
            // whole (validation only) and keep looking.
            if (!scan_string(&s, NULL, 0, NULL)) return false;
            continue;
        }
        s = probe;
        if (klen == 5 && memcmp(key, "views", 5) == 0 && scan_take(&s, ':')) {
            found = true;
        }
    }
    if (!found) return false;
    if (!scan_take(&s, '[')) return false;

    fridge_views_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (scan_take(&s, ']')) return false;  // an empty list is no list

    for (;;) {
        char *dst = parsed.count < FRIDGE_VIEWS_MAX
                        ? parsed.paths[parsed.count]
                        : NULL;
        size_t plen = 0;
        // Entries past the cap are validated but dropped (dst NULL).
        if (!scan_string(&s, dst, dst ? FRIDGE_VIEW_PATH_MAX : 0, &plen)) {
            return false;
        }
        if (plen == 0) return false;  // an empty path pulls nothing
        if (dst) parsed.count++;
        if (scan_take(&s, ',')) continue;
        if (scan_take(&s, ']')) break;
        return false;
    }
    if (parsed.count == 0) return false;
    *out = parsed;
    return true;
}

// Finds `key` at the top level of the object: scans string tokens
// until one matches and is followed by ':', leaving the cursor just
// past the colon. Strings that are not the key (including any inside
// nested values) are skipped whole. Same scanner discipline as
// fridge_manifest_parse.
static bool scan_find_key(scan_t *s, const char *key, size_t klen) {
    while (s->p < s->end) {
        scan_ws(s);
        if (s->p >= s->end) break;
        if (*s->p != '"') {
            s->p++;
            continue;
        }
        char buf[20];
        size_t len = 0;
        scan_t probe = *s;
        if (!scan_string(&probe, buf, sizeof(buf), &len)) {
            if (!scan_string(s, NULL, 0, NULL)) return false;
            continue;
        }
        *s = probe;
        if (len == klen && memcmp(buf, key, klen) == 0 && scan_take(s, ':')) {
            return true;
        }
    }
    return false;
}

// Parses a JSON integer at the cursor (after whitespace): an optional
// '-', then at least one digit. Stops at the first non-digit (a
// fraction or exponent is the caller's problem — the renderer writes
// plain epoch seconds). Saturates instead of overflowing.
static bool scan_int64(scan_t *s, int64_t *out) {
    scan_ws(s);
    bool neg = false;
    if (s->p < s->end && *s->p == '-') {
        neg = true;
        s->p++;
    }
    if (s->p >= s->end || *s->p < '0' || *s->p > '9') return false;
    uint64_t v = 0;
    while (s->p < s->end && *s->p >= '0' && *s->p <= '9') {
        unsigned d = (unsigned)(*s->p++ - '0');
        if (v > (UINT64_MAX - d) / 10) {
            v = UINT64_MAX;
        } else {
            v = v * 10 + d;
        }
    }
    if (neg) {
        *out = v > (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)v;
    } else {
        *out = v > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)v;
    }
    return true;
}

bool fridge_manifest_parse_meta(const char *data, size_t len,
                                fridge_manifest_meta_t *out) {
    if (!data || !out) return false;
    memset(out, 0, sizeof(*out));
    scan_t s = {data, data + len};
    if (scan_find_key(&s, "generated_at", 12)) {
        int64_t v = 0;
        if (scan_int64(&s, &v) && v > 0) {
            out->has_generated_at = true;
            out->generated_at = v;
        }
    }
    s = (scan_t){data, data + len};
    if (scan_find_key(&s, "content_version", 15)) {
        size_t vlen = 0;
        if (scan_string(&s, out->content_version,
                        sizeof(out->content_version), &vlen) && vlen > 0) {
            out->has_content_version = true;
        } else {
            out->content_version[0] = '\0';
        }
    }
    return out->has_generated_at || out->has_content_version;
}

unsigned fridge_views_next(unsigned index, unsigned count) {
    if (count == 0) return 0;
    return (index % count + 1) % count;
}

unsigned fridge_views_prev(unsigned index, unsigned count) {
    if (count == 0) return 0;
    return (index % count + count - 1) % count;
}

int fridge_views_find(const fridge_views_t *views, const char *path) {
    if (!views || !path) return -1;
    for (unsigned i = 0; i < views->count && i < FRIDGE_VIEWS_MAX; i++) {
        if (strcmp(views->paths[i], path) == 0) return (int)i;
    }
    return -1;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int fridge_base64_decode(const char *in, size_t in_len, uint8_t *out,
                         size_t out_cap) {
    if (!in || !out) return -1;
    size_t n = 0;
    unsigned acc = 0;
    int acc_bits = 0;
    bool padded = false;
    for (size_t i = 0; i < in_len; i++) {
        char c = in[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        if (c == '=') {
            padded = true;
            continue;
        }
        if (padded) return -1;  // data after padding
        int v = b64_value(c);
        if (v < 0) return -1;
        acc = (acc << 6) | (unsigned)v;
        acc_bits += 6;
        if (acc_bits >= 8) {
            acc_bits -= 8;
            if (n >= out_cap) return -1;
            out[n++] = (uint8_t)(acc >> acc_bits);
        }
    }
    // Leftover bits must be a partial byte only (2 or 4 bits); 6 means
    // the input length was impossible.
    if (acc_bits >= 6) return -1;
    return (int)n;
}
