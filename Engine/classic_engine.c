/*
 * Classic TTS engine harness: public API dispatch and shared helpers.
 * The per-engine Unicorn harnesses live in softvoice.c and
 * smoothtalker.c; both are ports of the Python reference harnesses from
 * the Classic TTS spike (softvoice_linux.py / smoothtalker_linux.py).
 *
 * The app ships empty: engine files are the user's own imports, passed
 * in by path, and are never bundled, copied or uploaded by this code.
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _POSIX_C_SOURCE 200809L
#include "classic_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CLASSIC_VERSION "classic-engine 1.0.0 (Unicorn harness)"

/* ------------------------------------------------------------------ */
/* Errors, clock, small helpers                                        */
/* ------------------------------------------------------------------ */

classic_status classic_fail(classic_engine *engine, classic_status status,
                            const char *fmt, ...) {
    if (engine) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(engine->last_error, sizeof(engine->last_error), fmt, ap);
        va_end(ap);
    }
    return status;
}

void classic_warn(classic_engine *engine, const char *fmt, ...) {
    if (!engine) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(engine->last_error, sizeof(engine->last_error), fmt, ap);
    va_end(ap);
}

void classic_clear_error(classic_engine *engine) {
    if (engine) engine->last_error[0] = '\0';
}

double classic_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

char *classic_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

const char *classic_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

bool classic_ieq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
        a++; b++;
    }
    return *a == *b;
}

bool classic_cancelled(classic_engine *engine) {
    return atomic_load_explicit(&engine->cancel_requested,
                                memory_order_relaxed) != 0;
}

uint8_t *classic_read_file(classic_engine *engine, const char *path,
                           size_t max_size, size_t *out_size,
                           classic_status *status) {
    *status = CLASSIC_OK;
    FILE *f = fopen(path, "rb");
    if (!f) {
        *status = classic_fail(engine, CLASSIC_ERR_FILE_MISSING,
                               "cannot open engine file '%s'",
                               classic_basename(path));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        *status = classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                               "cannot seek in engine file '%s'",
                               classic_basename(path));
        return NULL;
    }
    long len = ftell(f);
    if (len < 0 || (size_t)len > max_size) {
        fclose(f);
        *status = classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                               "engine file '%s' has implausible size %ld",
                               classic_basename(path), len);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = malloc(len > 0 ? (size_t)len : 1);
    if (!buf) {
        fclose(f);
        *status = classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                               "out of memory reading '%s'",
                               classic_basename(path));
        return NULL;
    }
    if (len > 0 && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        *status = classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                               "short read on engine file '%s'",
                               classic_basename(path));
        return NULL;
    }
    fclose(f);
    *out_size = (size_t)len;
    return buf;
}

/* ------------------------------------------------------------------ */
/* PCM emission                                                        */
/* ------------------------------------------------------------------ */

int classic_emit(classic_engine *engine, const int16_t *samples,
                 size_t count, int sample_rate) {
    if (count == 0) return 0;
    engine->samples_emitted += count;
    if (engine->callback &&
        engine->callback(engine->callback_userdata, samples, count,
                         sample_rate) != 0) {
        engine->callback_aborted = 1;
        atomic_store_explicit(&engine->cancel_requested, 1,
                              memory_order_relaxed);
        return 1;
    }
    return 0;
}

int classic_emit_u8(classic_engine *engine, const uint8_t *pcm8, size_t count,
                    int sample_rate, double gain, int16_t *scratch) {
    if (gain == 1.0) {
        for (size_t i = 0; i < count; i++)
            scratch[i] = (int16_t)(((int)pcm8[i] - 128) * 256);
    } else {
        for (size_t i = 0; i < count; i++) {
            double v = ((int)pcm8[i] - 128) * 256.0 * gain;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            scratch[i] = (int16_t)lrint(v);
        }
    }
    return classic_emit(engine, scratch, count, sample_rate);
}

/* ------------------------------------------------------------------ */
/* Text conversion                                                     */
/* ------------------------------------------------------------------ */

/* Decode one UTF-8 codepoint; returns bytes consumed (1 on error, with
 * *cp set to 0xFFFD). */
static size_t utf8_decode(const uint8_t *s, size_t remaining, uint32_t *cp) {
    uint8_t c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    int extra;
    uint32_t value, min_value;
    if ((c & 0xE0) == 0xC0)      { extra = 1; value = c & 0x1F; min_value = 0x80; }
    else if ((c & 0xF0) == 0xE0) { extra = 2; value = c & 0x0F; min_value = 0x800; }
    else if ((c & 0xF8) == 0xF0) { extra = 3; value = c & 0x07; min_value = 0x10000; }
    else { *cp = 0xFFFD; return 1; }
    if (remaining < (size_t)extra + 1) { *cp = 0xFFFD; return 1; }
    for (int i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        value = (value << 6) | (s[i] & 0x3F);
    }
    if (value < min_value || value > 0x10FFFF ||
        (value >= 0xD800 && value <= 0xDFFF)) {
        *cp = 0xFFFD;
        return 1;
    }
    *cp = value;
    return (size_t)extra + 1;
}

typedef int (*cp_map_fn)(uint32_t cp, uint8_t *out); /* bytes written, 1..3 */

static uint8_t *convert_text(const char *utf8, size_t *out_len,
                             cp_map_fn map) {
    size_t in_len = strlen(utf8);
    /* Worst case: every byte becomes "..." (3 bytes) plus NUL. */
    uint8_t *out = malloc(in_len * 3 + 1);
    if (!out) { *out_len = 0; return NULL; }
    size_t i = 0, n = 0;
    while (i < in_len) {
        uint32_t cp;
        size_t used = utf8_decode((const uint8_t *)utf8 + i, in_len - i, &cp);
        i += used;
        n += (size_t)map(cp, out + n);
    }
    out[n] = 0;
    *out_len = n;
    return out;
}

static int map_latin1(uint32_t cp, uint8_t *out) {
    if (cp < 0x100) { out[0] = (uint8_t)cp; return 1; }
    switch (cp) {
    case 0x2018: case 0x2019: case 0x02BC: out[0] = '\''; return 1;
    case 0x201C: case 0x201D: out[0] = '"'; return 1;
    case 0x2013: case 0x2014: case 0x2212: out[0] = '-'; return 1;
    case 0x2026: memcpy(out, "...", 3); return 3;
    case 0x20AC: out[0] = 0x80; return 1; /* euro, as in CP1252 */
    default: out[0] = '?'; return 1;
    }
}

/* Unicode codepoints for CP437 bytes 0x80..0xFF (the standard mapping,
 * matching Python's cp437 codec used by the reference harness). */
static const uint16_t cp437_high[128] = {
    0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,
    0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
    0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,
    0x00FF,0x00D6,0x00DC,0x00A2,0x00A3,0x00A5,0x20A7,0x0192,
    0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,
    0x00BF,0x2310,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
    0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,
    0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
    0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,
    0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
    0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,
    0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
    0x03B1,0x00DF,0x0393,0x03C0,0x03A3,0x03C3,0x00B5,0x03C4,
    0x03A6,0x0398,0x03A9,0x03B4,0x221E,0x03C6,0x03B5,0x2229,
    0x2261,0x00B1,0x2265,0x2264,0x2320,0x2321,0x00F7,0x2248,
    0x00B0,0x2219,0x00B7,0x221A,0x207F,0x00B2,0x25A0,0x00A0,
};

static int map_cp437(uint32_t cp, uint8_t *out) {
    if (cp < 0x80) { out[0] = (uint8_t)cp; return 1; }
    for (int i = 0; i < 128; i++) {
        if (cp437_high[i] == cp) { out[0] = (uint8_t)(0x80 + i); return 1; }
    }
    switch (cp) {
    case 0x2018: case 0x2019: case 0x02BC: out[0] = '\''; return 1;
    case 0x201C: case 0x201D: out[0] = '"'; return 1;
    case 0x2013: case 0x2014: case 0x2212: out[0] = '-'; return 1;
    case 0x2026: memcpy(out, "...", 3); return 3;
    default: out[0] = '?'; return 1;
    }
}

uint8_t *classic_utf8_to_latin1(const char *utf8, size_t *out_len) {
    return convert_text(utf8, out_len, map_latin1);
}

uint8_t *classic_utf8_to_cp437(const char *utf8, size_t *out_len) {
    return convert_text(utf8, out_len, map_cp437);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

classic_status classic_create(classic_engine_kind kind, classic_engine **out) {
    if (!out) return CLASSIC_ERR_BAD_ARGUMENT;
    *out = NULL;
    if (kind != CLASSIC_ENGINE_SOFTVOICE &&
        kind != CLASSIC_ENGINE_SMOOTHTALKER)
        return CLASSIC_ERR_BAD_ARGUMENT;
    classic_engine *engine = calloc(1, sizeof(*engine));
    if (!engine) return CLASSIC_ERR_NO_MEMORY;
    engine->kind = kind;
    atomic_init(&engine->cancel_requested, 0);
    *out = engine;
    return CLASSIC_OK;
}

classic_status classic_load(classic_engine *engine,
                            const char *base_path,
                            const char *language_path) {
    if (!engine || !base_path)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "classic_load: missing engine or base path");
    if (engine->kind == CLASSIC_ENGINE_SOFTVOICE && !language_path)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "classic_load: SoftVoice needs a language DLL path");
    classic_clear_error(engine);
    atomic_store_explicit(&engine->cancel_requested, 0, memory_order_relaxed);

    char *base_copy = classic_strdup(base_path);
    char *lang_copy = classic_strdup(language_path);
    if (!base_copy || (language_path && !lang_copy)) {
        free(base_copy);
        free(lang_copy);
        return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                            "classic_load: out of memory");
    }
    /* Discard any previous guest before replacing the files. */
    if (engine->kind == CLASSIC_ENGINE_SOFTVOICE) sv_destroy(engine);
    else st_destroy(engine);
    free(engine->base_path);
    free(engine->language_path);
    engine->base_path = base_copy;
    engine->language_path = lang_copy;
    engine->loaded = 0;

    classic_status status = (engine->kind == CLASSIC_ENGINE_SOFTVOICE)
                                ? sv_load(engine)
                                : st_load(engine);
    engine->loaded = (status == CLASSIC_OK);
    return status;
}

classic_status classic_synthesise(classic_engine *engine,
                                  const char *utf8_text,
                                  const classic_params *params,
                                  classic_pcm_callback callback,
                                  void *userdata) {
    if (!engine || !utf8_text || !params || !callback)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "classic_synthesise: missing argument");
    if (!engine->loaded)
        return classic_fail(engine, CLASSIC_ERR_NOT_LOADED,
                            "classic_synthesise: no engine files loaded");
    classic_clear_error(engine);
    atomic_store_explicit(&engine->cancel_requested, 0, memory_order_relaxed);
    engine->callback = callback;
    engine->callback_userdata = userdata;
    engine->callback_aborted = 0;
    engine->samples_emitted = 0;

    size_t text_len = 0;
    uint8_t *text = (engine->kind == CLASSIC_ENGINE_SOFTVOICE)
                        ? classic_utf8_to_latin1(utf8_text, &text_len)
                        : classic_utf8_to_cp437(utf8_text, &text_len);
    if (!text)
        return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                            "classic_synthesise: out of memory");
    classic_status status = (engine->kind == CLASSIC_ENGINE_SOFTVOICE)
                                ? sv_synthesise(engine, text, text_len, params)
                                : st_synthesise(engine, text, text_len, params);
    free(text);
    engine->callback = NULL;
    engine->callback_userdata = NULL;
    if (status == CLASSIC_ERR_CANCELLED && engine->last_error[0] == '\0')
        classic_warn(engine, "synthesis cancelled");
    return status;
}

void classic_cancel(classic_engine *engine) {
    if (!engine) return;
    atomic_store_explicit(&engine->cancel_requested, 1, memory_order_relaxed);
}

classic_status classic_get_capabilities(classic_engine *engine,
                                        classic_capabilities *out) {
    if (!engine || !out) return CLASSIC_ERR_BAD_ARGUMENT;
    if (engine->kind == CLASSIC_ENGINE_SMOOTHTALKER) {
        out->max_chars_per_call = 255;
        out->native_sample_rate = 8475;
        out->min_rate_multiplier = 0.63; /* measured, index 0 vs default 5 */
        out->max_rate_multiplier = 1.39; /* measured, index 9 vs default 5 */
    } else {
        out->max_chars_per_call = 512;
        out->native_sample_rate = 11025;
        out->min_rate_multiplier = 20.0 / 150.0;  /* SVSetRate range */
        out->max_rate_multiplier = 500.0 / 150.0;
    }
    return CLASSIC_OK;
}

const char *classic_last_error(classic_engine *engine) {
    return engine ? engine->last_error : "no engine";
}

void classic_destroy(classic_engine *engine) {
    if (!engine) return;
    if (engine->kind == CLASSIC_ENGINE_SOFTVOICE) sv_destroy(engine);
    else st_destroy(engine);
    free(engine->base_path);
    free(engine->language_path);
    free(engine);
}

const char *classic_version(void) {
    return CLASSIC_VERSION;
}
