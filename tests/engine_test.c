/*
 * Classic TTS engine harness: Linux test CLI.
 *
 * Synthesises WAVs through the C engine API from user-supplied engine
 * files (paths via argv; the proprietary files themselves are never
 * part of this tree). Used by tests/compare.py to verify the C harness
 * against the Python reference harnesses sample-for-sample.
 *
 * Usage:
 *   engine_test sv --base tibase32.dll --lang tieng32.dll [options]
 *   engine_test st --engine st_engine.bin [options]
 *
 * Options:
 *   --text "..."          text to speak (repeatable? no: one chunk set)
 *   --out file.wav        write 16-bit mono WAV at the native rate
 *   --personality N       SoftVoice personality 0..19 (11 = Colossus)
 *   --language en|es      SoftVoice language (must match --lang file)
 *   --rate-mult X         normalised rate multiplier (1.0 = default)
 *   --pitch-mult X        normalised pitch multiplier
 *   --volume X            normalised volume (1.0 = default)
 *   --tone 0|1            SmoothTalker tone
 *   --native-rate N       engine-native rate override
 *   --native-pitch N      engine-native pitch override
 *   --native-volume N     engine-native volume override (SmoothTalker)
 *   --chunk-limit N       split text into <=N-char chunks (sentence /
 *                         clause / word boundaries, as the reference
 *                         split_text); default: 255 for st, none for sv
 *   --repeat N            synthesise N times in one process (reuse test);
 *                         WAV/stats describe the last run, each run is
 *                         also hashed and printed
 *   --sequence a,b,c      SoftVoice: personalities to run in sequence in
 *                         one process (reuse/reset test), same text
 *   --cancel-after-ms N   call classic_cancel() from a thread after N ms
 *   --abort-after-samples N  PCM callback returns non-zero after N samples
 *   --then-text "..."     after a cancelled/failed run, synthesise this
 *                         and report (rebuild-after-cancel test)
 *   --reload-lang PATH    after the first run, classic_load again with
 *                         this language DLL (SoftVoice language switch)
 *                         and synthesise --then-text
 *
 * Exit status: 0 if the (last) synthesis returned CLASSIC_OK, else 1.
 * One machine-readable summary line is printed per synthesis:
 *   RESULT status=<int> samples=<n> rate=<hz> duration=<s> rms=<f>
 *          peak=<n> synth_ms=<f> xrt=<f> hash=<fnv1a64 hex> error="<...>"
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _POSIX_C_SOURCE 200809L
#include "classic_engine.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    int16_t *samples;
    size_t count, cap;
    int rate;
    long abort_after; /* -1 = never */
} collector;

static int collect(void *userdata, const int16_t *samples, size_t count,
                   int sample_rate) {
    collector *c = userdata;
    c->rate = sample_rate;
    if (c->count + count > c->cap) {
        size_t ncap = c->cap ? c->cap : 16384;
        while (ncap < c->count + count) ncap *= 2;
        int16_t *grown = realloc(c->samples, ncap * sizeof(int16_t));
        if (!grown) return 1;
        c->samples = grown;
        c->cap = ncap;
    }
    memcpy(c->samples + c->count, samples, count * sizeof(int16_t));
    c->count += count;
    if (c->abort_after >= 0 && (long)c->count >= c->abort_after) return 1;
    return 0;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t hash_samples(const int16_t *samples, size_t count) {
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *p = (const uint8_t *)samples;
    for (size_t i = 0; i < count * 2; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int write_wav(const char *path, const int16_t *samples, size_t count,
                     int rate) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t data_bytes = (uint32_t)(count * 2);
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4);
    uint32_t riff = 36 + data_bytes;
    memcpy(hdr + 4, &riff, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t fmt_len = 16;
    memcpy(hdr + 16, &fmt_len, 4);
    uint16_t audio_fmt = 1, channels = 1, bits = 16;
    uint32_t byte_rate = (uint32_t)rate * 2;
    uint16_t block_align = 2;
    memcpy(hdr + 20, &audio_fmt, 2);
    memcpy(hdr + 22, &channels, 2);
    memcpy(hdr + 24, &rate, 4);
    memcpy(hdr + 28, &byte_rate, 4);
    memcpy(hdr + 32, &block_align, 2);
    memcpy(hdr + 34, &bits, 2);
    memcpy(hdr + 36, "data", 4);
    memcpy(hdr + 40, &data_bytes, 4);
    fwrite(hdr, 1, 44, f);
    fwrite(samples, 2, count, f);
    fclose(f);
    return 0;
}

/* Chunking ported from the reference split_text(): sentence, then
 * clause, then word boundaries; mid-word only as a last resort.
 * Operates on bytes (test texts are ASCII; the engine counts encoded
 * bytes). Returns malloc'd array of malloc'd chunks. */
static char *xstrndup(const char *s, size_t n) {
    char *p = malloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}
static char *trim_dup(const char *s, size_t n) {
    while (n && (s[0] == ' ' || s[0] == '\t' || s[0] == '\n')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n'))
        n--;
    return xstrndup(s, n);
}

static char **split_text(const char *text, int limit, int *out_count) {
    int cap = 8, count = 0;
    char **chunks = malloc((size_t)cap * sizeof(char *));
    char *rest = trim_dup(text, strlen(text));
    while ((int)strlen(rest) > limit) {
        int window = limit + 1;
        int cut = -1;
        const char *sep_groups[2] = {".!?", ",;:"};
        for (int g = 0; g < 2 && cut < 0; g++) {
            int best = -1;
            for (const char *sep = sep_groups[g]; *sep; sep++) {
                for (int i = window - 2; i >= 0; i--) {
                    if (rest[i] == *sep && rest[i + 1] == ' ') {
                        if (i > best) best = i;
                        break;
                    }
                }
            }
            if (best > limit / 4) cut = best + 1;
        }
        if (cut < 0) {
            cut = -1;
            for (int i = window - 1; i >= 0; i--)
                if (rest[i] == ' ') { cut = i; break; }
        }
        if (cut <= 0) cut = limit;
        if (count == cap) {
            cap *= 2;
            chunks = realloc(chunks, (size_t)cap * sizeof(char *));
        }
        chunks[count++] = trim_dup(rest, (size_t)cut);
        char *next = trim_dup(rest + cut, strlen(rest + cut));
        free(rest);
        rest = next;
    }
    if (rest[0]) {
        if (count == cap) {
            cap *= 2;
            chunks = realloc(chunks, (size_t)cap * sizeof(char *));
        }
        chunks[count++] = rest;
    } else {
        free(rest);
    }
    *out_count = count;
    return chunks;
}

typedef struct {
    classic_engine *engine;
    int delay_ms;
} cancel_job;

static void *cancel_thread(void *arg) {
    cancel_job *job = arg;
    struct timespec ts = {job->delay_ms / 1000,
                          (long)(job->delay_ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
    classic_cancel(job->engine);
    return NULL;
}

static classic_status run_synth(classic_engine *engine, const char *text,
                                const classic_params *params, int chunk_limit,
                                collector *col, int cancel_after_ms,
                                double *synth_ms) {
    col->count = 0;
    col->rate = 0;
    pthread_t thread;
    cancel_job job = {engine, cancel_after_ms};
    int have_thread = 0;
    double t0 = now_s();
    if (cancel_after_ms >= 0 &&
        pthread_create(&thread, NULL, cancel_thread, &job) == 0)
        have_thread = 1;
    classic_status status = CLASSIC_OK;
    if (chunk_limit > 0) {
        int n_chunks = 0;
        char **chunks = split_text(text, chunk_limit, &n_chunks);
        for (int i = 0; i < n_chunks; i++) {
            status = classic_synthesise(engine, chunks[i], params, collect,
                                        col);
            if (status != CLASSIC_OK) {
                for (int j = i; j < n_chunks; j++) free(chunks[j]);
                break;
            }
            free(chunks[i]);
        }
        free(chunks);
    } else {
        status = classic_synthesise(engine, text, params, collect, col);
    }
    *synth_ms = (now_s() - t0) * 1000.0;
    if (have_thread) pthread_join(thread, NULL);
    return status;
}

static void report(classic_engine *engine, classic_status status,
                   const collector *col, double synth_ms) {
    double duration = col->rate ? (double)col->count / col->rate : 0;
    double sumsq = 0;
    int peak = 0;
    for (size_t i = 0; i < col->count; i++) {
        sumsq += (double)col->samples[i] * col->samples[i];
        int a = abs(col->samples[i]);
        if (a > peak) peak = a;
    }
    double rms = col->count ? sqrt(sumsq / (double)col->count) : 0;
    printf("RESULT status=%d samples=%zu rate=%d duration=%.4f rms=%.2f "
           "peak=%d synth_ms=%.2f xrt=%.2f hash=%016llx error=\"%s\"\n",
           (int)status, col->count, col->rate, duration, rms, peak,
           synth_ms, synth_ms > 0 ? duration * 1000.0 / synth_ms : 0,
           (unsigned long long)hash_samples(col->samples, col->count),
           classic_last_error(engine));
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc < 2 || (strcmp(argv[1], "sv") && strcmp(argv[1], "st"))) {
        fprintf(stderr, "usage: %s sv|st [options] (see header comment)\n",
                argv[0]);
        return 2;
    }
    int is_sv = !strcmp(argv[1], "sv");
    const char *base = NULL, *lang = NULL, *engine_path = NULL;
    const char *text = "Hello Charlie, this is a test.";
    const char *then_text = NULL, *out_path = NULL, *sequence = NULL;
    const char *reload_lang = NULL;
    classic_params params;
    memset(&params, 0, sizeof(params));
    params.rate_multiplier = 1.0;
    params.pitch_multiplier = 1.0;
    params.volume = 1.0;
    int chunk_limit = is_sv ? 0 : 255;
    int repeat = 1, cancel_after_ms = -1;
    long abort_after = -1;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--base")) { base = v; i++; }
        else if (!strcmp(a, "--lang")) { lang = v; i++; }
        else if (!strcmp(a, "--engine")) { engine_path = v; i++; }
        else if (!strcmp(a, "--text")) { text = v; i++; }
        else if (!strcmp(a, "--then-text")) { then_text = v; i++; }
        else if (!strcmp(a, "--reload-lang")) { reload_lang = v; i++; }
        else if (!strcmp(a, "--out")) { out_path = v; i++; }
        else if (!strcmp(a, "--sequence")) { sequence = v; i++; }
        else if (!strcmp(a, "--personality")) { params.personality_id = atoi(v); i++; }
        else if (!strcmp(a, "--language")) { params.language = v; i++; }
        else if (!strcmp(a, "--rate-mult")) { params.rate_multiplier = atof(v); i++; }
        else if (!strcmp(a, "--pitch-mult")) { params.pitch_multiplier = atof(v); i++; }
        else if (!strcmp(a, "--volume")) { params.volume = atof(v); i++; }
        else if (!strcmp(a, "--tone")) { params.tone = atoi(v); i++; }
        else if (!strcmp(a, "--native-rate")) {
            params.native_flags |= CLASSIC_NATIVE_RATE;
            params.native_rate = atoi(v); i++;
        } else if (!strcmp(a, "--native-pitch")) {
            params.native_flags |= CLASSIC_NATIVE_PITCH;
            params.native_pitch = atoi(v); i++;
        } else if (!strcmp(a, "--native-volume")) {
            params.native_flags |= CLASSIC_NATIVE_VOLUME;
            params.native_volume = atoi(v); i++;
        }
        else if (!strcmp(a, "--chunk-limit")) { chunk_limit = atoi(v); i++; }
        else if (!strcmp(a, "--repeat")) { repeat = atoi(v); i++; }
        else if (!strcmp(a, "--cancel-after-ms")) { cancel_after_ms = atoi(v); i++; }
        else if (!strcmp(a, "--abort-after-samples")) { abort_after = atol(v); i++; }
        else {
            fprintf(stderr, "unknown option %s\n", a);
            return 2;
        }
    }

    classic_engine *engine = NULL;
    classic_status status = classic_create(
        is_sv ? CLASSIC_ENGINE_SOFTVOICE : CLASSIC_ENGINE_SMOOTHTALKER,
        &engine);
    if (status != CLASSIC_OK) {
        fprintf(stderr, "classic_create failed: %d\n", (int)status);
        return 1;
    }
    printf("version=%s\n", classic_version());
    classic_capabilities caps;
    if (classic_get_capabilities(engine, &caps) == CLASSIC_OK)
        printf("capabilities max_chars=%d native_rate=%d rate_range=%.3f..%.3f\n",
               caps.max_chars_per_call, caps.native_sample_rate,
               caps.min_rate_multiplier, caps.max_rate_multiplier);

    double load_t0 = now_s();
    status = classic_load(engine, is_sv ? base : engine_path,
                          is_sv ? lang : NULL);
    printf("load status=%d load_ms=%.2f error=\"%s\"\n", (int)status,
           (now_s() - load_t0) * 1000.0, classic_last_error(engine));
    if (status != CLASSIC_OK) {
        classic_destroy(engine);
        return 1;
    }

    collector col = {NULL, 0, 0, 0, abort_after};
    double synth_ms = 0;

    if (sequence) {
        /* Personalities in sequence, one process, same text. */
        char *copy = strdup(sequence);
        for (char *tok = strtok(copy, ","); tok;
             tok = strtok(NULL, ",")) {
            params.personality_id = atoi(tok);
            printf("sequence personality=%d\n", params.personality_id);
            status = run_synth(engine, text, &params, chunk_limit, &col,
                               -1, &synth_ms);
            report(engine, status, &col, synth_ms);
            if (status != CLASSIC_OK) break;
        }
        free(copy);
    } else {
        for (int i = 0; i < repeat; i++) {
            status = run_synth(engine, text, &params, chunk_limit, &col,
                               cancel_after_ms, &synth_ms);
            report(engine, status, &col, synth_ms);
            if (status != CLASSIC_OK && !then_text) break;
            if (status != CLASSIC_OK) break;
        }
        if (reload_lang) {
            printf("reload-lang run:\n");
            status = classic_load(engine, base, reload_lang);
            printf("reload status=%d error=\"%s\"\n", (int)status,
                   classic_last_error(engine));
            if (status == CLASSIC_OK && then_text) {
                col.abort_after = -1;
                status = run_synth(engine, then_text, &params,
                                   chunk_limit, &col, -1, &synth_ms);
                report(engine, status, &col, synth_ms);
            }
        } else if (then_text) {
            printf("then-text run:\n");
            col.abort_after = -1;
            status = run_synth(engine, then_text, &params, chunk_limit,
                               &col, -1, &synth_ms);
            report(engine, status, &col, synth_ms);
        }
    }

    if (out_path && col.count) {
        if (write_wav(out_path, col.samples, col.count, col.rate) != 0)
            fprintf(stderr, "cannot write %s\n", out_path);
        else
            printf("wrote %s (%zu samples @ %d Hz)\n", out_path, col.count,
                   col.rate);
    }
    free(col.samples);
    classic_destroy(engine);
    return status == CLASSIC_OK ? 0 : 1;
}
