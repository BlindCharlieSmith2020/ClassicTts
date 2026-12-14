# Classic TTS engine harness (C / Unicorn)

The real implementation behind `include/classic_engine.h`: a Unicorn
harness that runs the user's own SoftVoice DLLs and SmoothTalker engine
image. The app ships empty — engine files are user imports passed in by
path, and nothing here bundles, copies or uploads them.

This is a faithful C port of the Python reference harnesses from the
Classic TTS spike (`softvoice_linux.py`, `smoothtalker_linux.py`), and
is verified sample-for-sample against them (see Verification).

## Files

| File | What |
| --- | --- |
| `include/classic_engine.h` | Public C API (Swift sees this via the module map) |
| `classic_engine.c` | API dispatch, errors, PCM emission, UTF-8 → Latin-1/CP437 conversion |
| `softvoice.c` | 32-bit PE loader + import stubs + `waveOutWrite` capture |
| `smoothtalker.c` | 16-bit real-mode guest + Sound Blaster DSP/DMA capture |
| `classic_internal.h` | Shared internals (not public API) |
| `../tests/engine_test.c` | Linux test CLI (WAV out, stats, cancel/reuse tests) |
| `../tests/compare.py` | C-vs-Python sample-exact comparison suite |
| `../tests/Makefile` | Linux test build (system or pip Unicorn) |

Licence: GPL-2.0-or-later (the combined work links Unicorn, GPL-2.0).
SmoothTalker harness design follows Josh Kennedy's SmoothTalker/Dr.
Sbaitso NVDA add-on (MIT); SoftVoice API usage follows svWebspeak and
softvoice-sapi5 (MIT).

## SoftVoice (`softvoice.c`)

- PE32 loader: headers + sections mapped at the DLLs' preferred bases
  (tibase `0x1C000000`, tieng `0x1C200000`, tispan `0x1C400000`), base
  relocations (HIGHLOW) applied if a DLL has to move, exports parsed
  (decorated `_SVTTS@32` style with undecorated fallback), imports
  resolved to host stubs. Guest code is treated as untrusted: file
  size caps, MZ/PE/machine/section validation, all directory walks
  bounds-checked.
- Guest map identical to the reference: stack 4 MB `0x20000000`, heap
  arena 64 MB `0x30000000` (same bump/free-list allocator, zeroed
  allocations), import stubs `0x40000000`, sentinel `0x50000000`, host
  scratch `0x51000000` including the exact MSVC `_pctype` table (wrong
  bits hang the letter-to-sound rules — and a mistyped table entry for
  `z` audibly changed output during development; the table is now
  generated, and `compare.py` has a regression case).
- ~50 import stubs: MSVCRT40 (malloc/calloc/realloc/free, string/ctype
  with reference-exact semantics, `_initterm` deliberately skipped,
  `time` fixed, `fopen` restricted to the two imported DLLs),
  KERNEL32 (Global/Local alloc, `LoadLibraryA`/`GetProcAddress`
  answered from the preloaded DLLs), USER32 (window class/message
  queue), WINMM (`waveOutWrite` capture, `MM_WOM_DONE` delivery,
  `timeSetEvent` timer pump, virtual `timeGetTime`). Unhandled imports
  log to stderr, are recorded in `classic_last_error`, and return 0,
  as the reference does.
- Call sequence: DllMain (language DLL, then base), `SVOpenSpeech`
  with flags language|8-bit|11025 Hz (English `0x1`, Spanish `0x2` —
  Spanish verified), pump, then per utterance `SVSetPersonality`,
  optional `SVSetRate`/`SVSetPitch`, `SVTTS`, then message/timer pump
  until quiet. Audio is 8-bit unsigned 11025 Hz mono in 4096-byte
  buffers; trailing silence padding is held back during streaming and
  dropped at the end, matching the reference WAVs exactly.
- **A fresh guest is built for every utterance**, exactly like the
  reference's fresh `Host` per `synth()`. Measured why: the engine
  does not survive `SVCloseSpeech`/re-open (handle returns 0,
  rc 7009), and reusing one guest makes the second utterance drift
  (64 samples off by 1 LSB) and later utterances fail. DLL bytes are
  cached at `classic_load`, so rebuild is just
  uc_open/map/DllMain/OpenSpeech (~7–50 ms on this VM, inside the
  synth time). The guest built by `classic_load` is used for the
  first utterance.
- Chunk limit 512 chars, enforced loudly (`CLASSIC_ERR_BAD_ARGUMENT`):
  measured 514 chars render, 520 silently produce no audio.

## SmoothTalker (`smoothtalker.c`)

- Unicorn x86-16 real mode, 0x110000 bytes RAM at linear 0, engine
  image (`SBR1` header + DOS memory snapshot) written verbatim.
  Text buffer `res_seg:res_bx+0x20`, length byte + CP437 text,
  255-char structural limit enforced loudly. Settings block at
  buffer+0x200: (gender, tone, volume, pitch, speed), applied with
  the AL=2 call before every utterance; AL=7 speaks.
- Sound Blaster DSP + 8237 DMA emulation on IN/OUT hooks (reset,
  time-constant → 8475 Hz, DMA output commands, version 2.1); armed
  DMA blocks are copied out, streamed to the PCM callback, and IRQ7
  is delivered through IVT vector 0x0F. INT 21h/16h/1Ah hooks and the
  2000-block BIOS-tick advance match the reference.
- Emulator is built once and reused (TSR); after any non-clean exit
  (cancel/stall/fault/silence-block end) it is rebuilt from the
  pristine image before the next utterance, as the reference does.
  Silence/stall endings that produced audio return `CLASSIC_OK` with
  a warning in `classic_last_error` (reference behaviour); with no
  audio they are loud `CLASSIC_ERR_TIMEOUT`.

## Parameter mapping

Normalised `classic_params` (1.0 = default everywhere; see the header
for the full contract):

- **SoftVoice rate**: multiplier 1.0 leaves the personality preset's
  rate alone; otherwise `SVSetRate(round(150 × mult))` clamped
  20–500 wpm (measured linear: 75 → 2.04× duration, 300 → 0.50×).
- **SoftVoice pitch**: 1.0 leaves the preset; otherwise
  `SVSetPitch(round(100 × mult))` clamped 10–400 (percent; 100
  measured identical to default).
- **SoftVoice volume**: digital gain, 1.0 = unity (Colossus peaks at
  32512/32768 — gain-stage in Swift if needed).
- **SmoothTalker rate/pitch**: nearest 0–9 index by measured tables
  (rate index 0 ≈ 0.63×, 9 ≈ 1.39× of default; pitch ≈ 52–154 Hz
  median F0). Residual rate is Swift's time-stretch job.
- **SmoothTalker volume**: index = `round(5 × volume)` clamped 0–9,
  so volume 1.0 = default index 5 (what Swift passes today) and
  1.8 reaches index 9. Tone is the engine's 0/1 control.
- `native_flags`/`native_*` fields (appended to `classic_params`,
  zero-init safe) let tests/diagnostics request exact native values.

API changes from the skeleton header (backwards compatible):
native-override fields, `CLASSIC_ERR_NOT_LOADED` (-9),
`CLASSIC_ERR_ENGINE_ERROR` (-10), measured capabilities
(SoftVoice 512 chars/11025 Hz/0.133–3.333×; SmoothTalker
255 chars/8475 Hz/0.63–1.39× — note the stub's 22050 Hz claim was
wrong; native capture is 8475 Hz), specified cancel/watchdog/chunk
semantics. `classic_load` brings the guest fully up so bad files
fail at load; language is inferred from the language DLL file name
(`*span*` = Spanish) and a mismatched `params.language` fails with
`CLASSIC_ERR_NOT_LOADED` until `classic_load` switches it.

## Cancel and watchdog

`classic_cancel` (any thread) sets an atomic flag; the synthesising
thread polls it from Unicorn hooks (import stubs + block hook for
SoftVoice, block hook + DMA-segment boundaries for SmoothTalker) and
between guest calls, and is the only thread that calls `uc_emu_stop`
— no cross-thread Unicorn calls. A PCM callback returning non-zero
aborts the same way. After cancel/fault/timeout the guest context is
discarded and rebuilt on next use; loaded-file state is kept, and the
next utterance works (tested). Watchdogs: per-guest-call `uc_emu_start`
timeout plus a 90 s synthesis deadline (SoftVoice), 50M-instruction
segments + 4096 DMA blocks + deadline (SmoothTalker).

## Verification (Linux, this VM)

`tests/compare.py` generates reference PCM with the Python harnesses
and compares the C CLI output. **40/40 cases sample-exact**
(correlation 1.000000, max diff 0), including:

- SoftVoice Male (58877 samples, 5.340 s, RMS 2107.0, peak 17920)
  and Colossus (57541, 5.219 s, RMS 4277.3, peak 32512);
  all 20 personalities; rate 75/300, pitch 50/200, multipliers,
  volume gain, Spanish, forced base relocation, 449-char single
  call, 540-char chunked, reuse sequence, repeat determinism.
- SmoothTalker default (36072 @ 8475 Hz, 4.256 s, RMS 3528.7,
  peak 27648), rate 9 (25921, 3.059 s), rate/pitch/volume/tone
  extremes, multiplier mapping, 540-char chunked (283000 samples),
  over-long rejection, repeat determinism.
- Thread cancel + callback abort + rebuild-after-cancel for both
  engines; missing/invalid file, language mismatch and personality
  range errors. ASan/UBSan clean; `-Wall -Wextra` clean.

Timing (shared-vCPU VM, Unicorn JIT, same libunicorn 2.1.4 as the
Python venv): SoftVoice ≈ 17–19× real time (Male 5.34 s in ~300 ms
including guest rebuild; Python ~310 ms), SmoothTalker ≈ 45–60×
real time (4.26 s in ~87 ms; Python ~600 ms — the C hooks are much
cheaper than Python's). **iOS will run Unicorn's TCG interpreter
(no JIT)** — expect roughly an order of magnitude slower; streaming
per buffer/block is already how both harnesses emit PCM, and the
on-device benchmark remains the key unknown.

## Building / testing on Linux

```sh
cd tests && make            # system Unicorn via pkg-config, else pip unicorn
                            # from the spike venvs; or UNICORN_DIR=/path/to/pkg
../../classic-tts-spike/work/venv-sv/bin/python compare.py   # full suite
./engine_test sv --base /path/tibase32.dll --lang /path/tieng32.dll \
    --personality 11 --text "This is the voice of Colossus." --out /tmp/c.wav
./engine_test st --engine /path/st_engine.bin --native-rate 9 \
    --text "Hello Charlie." --out /tmp/s.wav
```

Engine file paths are always supplied by the caller; test WAVs go to
`/tmp`. Debug hooks (off by default): `CLASSIC_DEBUG=1` logs SoftVoice
import calls to stderr; `CLASSIC_SV_FORCE_RELOC=1` loads the DLLs at
shifted bases to exercise relocations.

## iOS integration notes

- `project.yml` currently compiles `Engine/*.c` into both targets;
  these sources need Unicorn headers + the static x86-only Unicorn
  build linked (`-lunicorn -lc++`), per the TODO already in
  `project.yml` / `scripts/build-unicorn-ios.sh`. No Unicorn binaries
  are vendored here.
- Sources are plain C11 (`_POSIX_C_SOURCE` for `clock_gettime` in
  `classic_engine.c`); the header is C++-clean for the Swift module.
- Memory: SoftVoice guest maps ~70 MB of virtual regions (mostly the
  64 MB heap arena; actual use is well under 1 MB) plus cached DLL
  bytes (~400 KB); SmoothTalker maps 1.1 MB + the ~640 KB image.
  Unicorn maps are host allocations — watch the extension memory
  budget on device; the heap arena size is a one-line change if
  needed.
- Swift chunking should use `classic_get_capabilities`
  (512 / 255 chars); the harness rejects over-long chunks rather
  than truncating.
