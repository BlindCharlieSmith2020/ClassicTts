/*
 * Classic TTS engine harness: shared internals for classic_engine.c,
 * softvoice.c and smoothtalker.c. Not part of the public API.
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC_INTERNAL_H
#define CLASSIC_INTERNAL_H

#include "classic_engine.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct classic_engine {
    classic_engine_kind kind;
    char last_error[512];
    /* Set by classic_cancel() from any thread; polled by hooks and
     * between guest calls on the synthesising thread. Cleared when a
     * synthesis (or load) starts. */
    atomic_int cancel_requested;
    int loaded;              /* classic_load succeeded; files remembered */
    char *base_path;         /* copied paths of user-imported files */
    char *language_path;     /* SoftVoice only; NULL for SmoothTalker */
    void *impl;              /* sv_state* or st_state* */
    /* Per-synthesis PCM sink, set by classic_synthesise. */
    classic_pcm_callback callback;
    void *callback_userdata;
    int callback_aborted;    /* callback returned non-zero */
    uint64_t samples_emitted;
};

/* Record a formatted error detail and return the status, for
 * `return classic_fail(engine, CLASSIC_ERR_..., "...", ...);` */
classic_status classic_fail(classic_engine *engine, classic_status status,
                            const char *fmt, ...);
/* Record a warning detail without failing (abnormal-but-usable exit). */
void classic_warn(classic_engine *engine, const char *fmt, ...);
void classic_clear_error(classic_engine *engine);

/* Deliver PCM to the caller's callback. Returns 0 normally, non-zero if
 * the callback asked to abort (cancel flag is then set). */
int classic_emit(classic_engine *engine, const int16_t *samples,
                 size_t count, int sample_rate);

/* Convert 8-bit unsigned PCM to 16-bit signed ((b - 128) << 8, the
 * reference harnesses' conversion) with an optional digital gain
 * (1.0 = exact conversion), and emit it. `scratch` must hold `count`
 * int16_t. Returns classic_emit's result. */
int classic_emit_u8(classic_engine *engine, const uint8_t *pcm8, size_t count,
                    int sample_rate, double gain, int16_t *scratch);

bool classic_cancelled(classic_engine *engine);

/* Monotonic clock, seconds. */
double classic_now(void);

/* Read a whole file (user-imported engine file). Returns malloc'd buffer
 * or NULL with *status set (FILE_MISSING / FILE_INVALID if over max_size
 * / NO_MEMORY) and last_error filled. */
uint8_t *classic_read_file(classic_engine *engine, const char *path,
                           size_t max_size, size_t *out_size,
                           classic_status *status);

char *classic_strdup(const char *s);
const char *classic_basename(const char *path);
bool classic_ieq(const char *a, const char *b); /* ASCII case-insensitive */

/* UTF-8 -> single-byte engine encodings. Return malloc'd NUL-terminated
 * buffer and byte length (excluding NUL). Unrepresentable codepoints and
 * invalid UTF-8 bytes become '?'. Embedded NULs in the input end the
 * text (the public API takes a C string). */
uint8_t *classic_utf8_to_latin1(const char *utf8, size_t *out_len);
uint8_t *classic_utf8_to_cp437(const char *utf8, size_t *out_len);

/* Per-engine implementations. Each owns engine->impl. */
classic_status sv_load(classic_engine *engine);
classic_status sv_synthesise(classic_engine *engine, const uint8_t *text,
                             size_t text_len, const classic_params *params);
void sv_destroy(classic_engine *engine);

classic_status st_load(classic_engine *engine);
classic_status st_synthesise(classic_engine *engine, const uint8_t *text,
                             size_t text_len, const classic_params *params);
void st_destroy(classic_engine *engine);

#endif /* CLASSIC_INTERNAL_H */
