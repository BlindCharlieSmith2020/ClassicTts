/*
 * Classic TTS engine: C API for the Unicorn harness that runs the user's own
 * SoftVoice DLLs and SmoothTalker engine image. The app ships empty; every
 * file path passed in here points at a file the user imported. Nothing in
 * this harness bundles, copies or uploads those files.
 *
 * Implementation: classic_engine.c (dispatch/common), softvoice.c (32-bit
 * PE loader + import stubs + waveOut capture), smoothtalker.c (16-bit
 * real-mode guest + Sound Blaster DSP/DMA capture). Behaviour is a faithful
 * port of the Python reference harnesses softvoice_linux.py and
 * smoothtalker_linux.py from the Classic TTS spike; see Engine/README.md.
 *
 * Changes from the original skeleton header (all backwards compatible for
 * a zero-initialised classic_params, as Swift constructs it):
 *   - classic_params gained native-override fields guarded by native_flags
 *     (diagnostics/tests can ask for an exact engine-native rate/pitch/
 *     volume index instead of a normalised multiplier).
 *   - New status codes CLASSIC_ERR_NOT_LOADED and CLASSIC_ERR_ENGINE_ERROR
 *     so "no files loaded" and "the guest engine itself reported an error"
 *     are distinguishable from argument/fault/timeout failures.
 *   - Capabilities now carry measured values (see classic_capabilities).
 *   - Parameter mapping, chunk-limit enforcement, cancel and watchdog
 *     semantics are specified below instead of left as TODOs.
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 * (The combined work links Unicorn, GPL-2.0.)
 */
#ifndef CLASSIC_ENGINE_H
#define CLASSIC_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLASSIC_OK = 0,
    CLASSIC_ERR_NOT_IMPLEMENTED = -1, /* stub build: harness not present */
    CLASSIC_ERR_BAD_ARGUMENT = -2,
    CLASSIC_ERR_FILE_MISSING = -3,
    CLASSIC_ERR_FILE_INVALID = -4,    /* header/size/identification check failed */
    CLASSIC_ERR_GUEST_FAULT = -5,     /* emulated code faulted; context discarded */
    CLASSIC_ERR_TIMEOUT = -6,         /* watchdog: instruction/time budget exceeded */
    CLASSIC_ERR_CANCELLED = -7,
    CLASSIC_ERR_NO_MEMORY = -8,
    CLASSIC_ERR_NOT_LOADED = -9,      /* synthesise before load, or wrong language loaded */
    CLASSIC_ERR_ENGINE_ERROR = -10    /* guest engine reported an error (see last_error) */
} classic_status;

typedef enum {
    CLASSIC_ENGINE_SOFTVOICE = 1,   /* 32-bit x86 DLLs under Unicorn */
    CLASSIC_ENGINE_SMOOTHTALKER = 2 /* 16-bit DOS image under Unicorn */
} classic_engine_kind;

/* Opaque engine instance. One instance per kind per process; NOT
 * thread-safe. All calls for an instance must be serialised by the caller
 * (the Swift SpeechRenderer lock), except classic_cancel(), which may be
 * called from any thread while a synthesis is running. */
typedef struct classic_engine classic_engine;

/* Bits for classic_params.native_flags. When a bit is set, the matching
 * native_* field replaces the value derived from the normalised fields:
 *   SoftVoice:   native_rate = SVSetRate value (words/min, 20..500,
 *                150 = default), native_pitch = SVSetPitch value
 *                (percent, 100 = default). native_volume is ignored
 *                (SoftVoice volume is a digital gain, see below).
 *   SmoothTalker: native_rate / native_pitch / native_volume are the
 *                engine's own 0..9 indices (5 = default for all three).
 * A zero-initialised classic_params has native_flags == 0, i.e. pure
 * normalised mapping. */
#define CLASSIC_NATIVE_RATE   0x01
#define CLASSIC_NATIVE_PITCH  0x02
#define CLASSIC_NATIVE_VOLUME 0x04

/* Normalised synthesis parameters. Mapping onto native controls:
 *
 * SoftVoice:
 *   personality_id 0..19 (11 = Colossus), applied with SVSetPersonality.
 *   language "en" or "es"; must match the language DLL given to
 *     classic_load, otherwise CLASSIC_ERR_NOT_LOADED (call classic_load
 *     again with the other DLL to switch). NULL means "whatever is loaded".
 *   rate_multiplier: 1.0 leaves the personality preset's own rate alone
 *     (so Fast Fred stays fast); any other value calls SVSetRate with
 *     round(150 * multiplier) clamped to 20..500 words/min. Measured:
 *     rate is linear in words/min (75 -> 2.04x duration, 300 -> 0.50x).
 *   pitch_multiplier: 1.0 leaves the preset pitch alone; otherwise
 *     SVSetPitch(round(100 * multiplier)) clamped to 10..400 (percent;
 *     100 measured identical to default, 50 lower, 200 higher).
 *   volume: digital gain applied to the captured PCM. 1.0 = unity (the
 *     engine's own level; Colossus peaks near full scale). 0.0 = silence.
 *   tone: ignored.
 *
 * SmoothTalker (native indices 0..9, default 5):
 *   rate_multiplier: nearest index by measured speed relative to index 5
 *     (index 0 ~= 0.63x, index 9 ~= 1.39x). Residual rate is the caller's
 *     time-stretch problem, as before.
 *   pitch_multiplier: nearest index by measured median F0 relative to
 *     index 5 (~52 Hz at 0, ~91 Hz at 5, ~154 Hz at 9).
 *   volume: 1.0 = default index 5; index = round(5 * volume) clamped to
 *     0..9 (so 1.8 reaches index 9). volume <= 0 emits silence.
 *   tone: 0/1 engine tone control. personality_id/language ignored.
 *
 * Multipliers <= 0 or NaN are treated as 1.0. */
typedef struct {
    int personality_id;     /* SoftVoice 0..19 (11 = Colossus) */
    const char *language;   /* "en" or "es" (SoftVoice); ignored by SmoothTalker */
    double rate_multiplier; /* 1.0 = engine/preset default */
    double pitch_multiplier;/* 1.0 = engine/preset default */
    double volume;          /* 1.0 = engine default level; see above */
    int tone;               /* SmoothTalker tone on/off; ignored by SoftVoice */
    /* Native overrides (see CLASSIC_NATIVE_* above). Appended after the
     * original fields; zero-initialisation keeps the old behaviour. */
    int native_flags;
    int native_rate;
    int native_pitch;
    int native_volume;
} classic_params;

/* PCM callback. Samples are mono signed 16-bit at sample_rate Hz, the
 * engine's native rate (SoftVoice 11025, SmoothTalker 8475; both captured
 * as 8-bit unsigned and converted by the harness as (b - 128) << 8, then
 * SoftVoice's volume gain is applied). SoftVoice's trailing silence
 * padding (final waveOut buffer) is trimmed, matching the reference
 * harness; SmoothTalker blocks are delivered exactly as captured.
 * The buffer is only valid for the duration of the call.
 * Return non-zero to abort synthesis (treated as CLASSIC_ERR_CANCELLED).
 * The callback runs on the synthesising thread, inside emulation hooks;
 * it must not call back into this API for the same instance. */
typedef int (*classic_pcm_callback)(void *userdata,
                                    const int16_t *samples,
                                    size_t count,
                                    int sample_rate);

/* What a loaded engine can do, so the caller can chunk and map correctly.
 * Measured values:
 *   SoftVoice:   max 512 chars/call (measured: 514 chars render, 520
 *                silently produce no audio, so the harness enforces
 *                512 loudly instead),
 *                11025 Hz, rate 20..500 wpm around the 150 default.
 *   SmoothTalker: max 255 chars/call (structural: one length byte),
 *                8475 Hz, rate index range ~= 0.63x..1.39x of default. */
typedef struct {
    int max_chars_per_call;
    int native_sample_rate;
    double min_rate_multiplier; /* native range relative to default */
    double max_rate_multiplier;
} classic_capabilities;

/* Create an engine instance. Does not load any files yet. */
classic_status classic_create(classic_engine_kind kind, classic_engine **out);

/* Load user-imported engine files and bring the guest up (validate, map,
 * run DllMain / apply parameters, open speech), so file problems fail
 * here, loudly, not at first utterance.
 * SoftVoice: base_path = tibase32.dll, language_path = tieng32.dll or
 *            tispan32.dll (language inferred from the file name: a name
 *            containing "span" is Spanish, anything else English).
 * SmoothTalker: base_path = engine image, language_path = NULL.
 * Paths are copied; the caller keeps ownership of the strings.
 * May be called again to switch language / replace files: the old guest
 * context is discarded first. Validation (size caps, MZ/PE headers for
 * DLLs, "SBR1" header for the SmoothTalker image) happens here as well
 * as in Swift: guest code is untrusted input. */
classic_status classic_load(classic_engine *engine,
                            const char *base_path,
                            const char *language_path);

/* Synthesise one chunk of UTF-8 text, streaming PCM to the callback.
 * The chunk must respect capabilities.max_chars_per_call (counted after
 * conversion to the engine's single-byte encoding: Latin-1 for SoftVoice,
 * CP437 for SmoothTalker; unrepresentable characters become '?').
 * Over-long chunks fail with CLASSIC_ERR_BAD_ARGUMENT rather than being
 * silently truncated; chunking longer text is the caller's job.
 * Blocks until done, cancelled, faulted or timed out. After
 * CLASSIC_ERR_CANCELLED / _GUEST_FAULT / _TIMEOUT the guest context is
 * discarded and rebuilt from the loaded files on next use, so the next
 * call still works (the loaded-file state is kept). */
classic_status classic_synthesise(classic_engine *engine,
                                  const char *utf8_text,
                                  const classic_params *params,
                                  classic_pcm_callback callback,
                                  void *userdata);

/* Ask a running synthesis to stop. Safe from any thread. Sets an atomic
 * flag that the harness polls from Unicorn hooks (import stubs / block
 * hook) and between guest calls; uc_emu_stop is only ever called from
 * the synthesising thread, so no cross-thread Unicorn calls are made.
 * A cancel issued while nothing is running has no effect on the next
 * synthesis (the flag is cleared when a synthesis starts). */
void classic_cancel(classic_engine *engine);

/* Fill in capabilities. Works before classic_load too (values are a
 * property of the engine kind), so chunking can be planned early. */
classic_status classic_get_capabilities(classic_engine *engine,
                                        classic_capabilities *out);

/* Human-readable detail for the last error on this instance (diagnostics
 * screen; never includes file contents). Buffer owned by the engine.
 * Also set (as a warning) when a synthesis succeeded via an abnormal
 * guest exit path, e.g. SmoothTalker ending on silence blocks. */
const char *classic_last_error(classic_engine *engine);

/* Unload files and free the instance. NULL is accepted. The guest is
 * simply discarded (the SoftVoice engine does not survive a polite
 * shutdown/re-init cycle; a fresh guest is built per load). */
void classic_destroy(classic_engine *engine);

const char *classic_version(void);

#ifdef __cplusplus
}
#endif
#endif /* CLASSIC_ENGINE_H */
