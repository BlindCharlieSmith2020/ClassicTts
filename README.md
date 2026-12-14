# Classic TTS for iOS

SoftVoice (20 personalities, English, Spanish optional) and SmoothTalker as
real VoiceOver voices on iPhone and iPad, in one small app.

**The app ships empty.** It contains no SoftVoice DLLs, no SmoothTalker
engine image, and no extracted voice data. You import your own copies of the
engine files; the app stores them in the shared App Group container, and the
speech extension runs them under the Unicorn CPU emulator in interpreter
mode (no JIT). CI fails the build if a proprietary engine file ever appears
in this repository or in the IPA.

Out of scope, by Charlie's earlier choices: Keynote Gold (iBestSpeech
exists), Microsoft voices, DECtalk, WinTalker.

## Charlie's test steps

Install with **AltStore** (see "Sideloadly" below), then open **Classic TTS**.
Headings, in order, for the VoiceOver headings rotor: **Engine files**,
**How to import**, **Voices**, **Test a voice**, **Settings**,
**Diagnostics**, **About and licence**. (If the install has no shared
container, an extra heading **VoiceOver cannot see these files yet** appears
after How to import.)

1. Get your engine files onto the iPhone (AirDrop, iCloud Drive, or Files):
   - SoftVoice: `tibase32.dll` **and** `tieng32.dll` together — both are
     required. `TISPAN32.DLL` is optional, for the Spanish voices.
   - SmoothTalker: `engine.bin` (the names `smoothtalker.bin` and
     `st_engine.bin` are also accepted).
2. In Classic TTS, under **Engine files**, tap **Import engine files** and
   choose the files in the Files picker (several at once is fine). Each
   result is announced, for example "tibase32.dll imported." A wrong or
   damaged file is refused with a spoken reason, and any file you imported
   earlier for that slot stays in place.
   - Alternatives: put the files in Files, under On My iPhone, Classic TTS,
     then tap **Check Files folder for engine files**; or use "Open in
     Classic TTS" on a file in Files or AirDrop.
3. Under **Voices**, check the summary, for example "SoftVoice English is
   ready: 20 voices, including Colossus. SmoothTalker is ready: 1 voice."
4. Under **Test a voice**, tap **Test Colossus** and **Test SmoothTalker**.
   **Stop test** appears while a sample is playing. A failure is announced
   with the reason.
5. Choose the voice for VoiceOver: Settings, Accessibility, VoiceOver,
   Speech, Voices — look for **SoftVoice Colossus** (and the other 19
   SoftVoice personalities) and **SmoothTalker**. If the list has not
   refreshed, leave the Voices screen and open it again, or turn VoiceOver
   off and on.
6. Try your usual speaking rate. SmoothTalker's own fastest speed is only
   about 1.39× normal, so Classic TTS stretches the audio further (WSOLA)
   to reach fast VoiceOver rates. If fast speech sounds rough, lower
   **Maximum SmoothTalker stretch** under **Settings**.
7. If anything is wrong, go to **Diagnostics**, read the text there, and tap
   **Copy diagnostics** to paste it into a message to Charlotte. It says
   whether the shared container exists, which files are imported (with
   sizes and SHA-256 prefixes), whether their hashes still match, and what
   the VoiceOver extension last saw.

Settings, under **Settings**: **List Spanish SoftVoice voices** (needs
`TISPAN32.DLL` too), **SmoothTalker tone**, and **Maximum SmoothTalker
stretch**. To remove a file, use its **Remove …** button under
**Engine files**; your original file is never touched.

### Sideloadly (no shared container)

AltStore re-signing preserves the App Group, so the app and the VoiceOver
extension share the imported files. Sideloadly does not register App
Groups: the app and extension get separate private containers, and engine
files (65–660 KB each) are far too large to pass through the shared
keychain the way small settings do. Classic TTS detects this and says so
plainly — heading **VoiceOver cannot see these files yet** — instead of
failing silently. Test buttons still work in the app; VoiceOver lists only
a placeholder voice, "Classic TTS (import engine files)". The fix is to
reinstall with AltStore and import the files again.

## How it works

```
Host app (SwiftUI)                    Speech extension (.appex)
  import engine files                   AVSpeechSynthesisProviderAudioUnit
  test buttons, settings,               speechVoices (only voices whose
  diagnostics                           files are visible; else placeholder)
        │                               SSML → chunks → render queue
        ▼                               pending-audio buffer + render block
  App Group container                         │
    group.nz.charlie.classictts               ▼
    Engines/softvoice/tibase32.dll    Shared/ (compiled into both targets)
    Engines/softvoice/tieng32.dll     VoiceCatalog, Settings, EngineFileStore,
    Engines/softvoice/tispan32.dll    AppGroup, SSMLText, TextChunker,
    Engines/smoothtalker/engine.bin   ProsodyMapping, TimeStretch,
    Engines/manifest.json             SpeechRenderer, ClassicLog
                                              │
                                              ▼
                                      Engine/ C API (classic_engine.h)
                                      Unicorn harness (x86 guest, TCI
                                      interpreter, no JIT)
                                        ├─ SoftVoice: 32-bit PE loader,
                                        │  Windows imports stubbed natively
                                        └─ SmoothTalker: 16-bit real-mode
                                           guest, Sound Blaster capture
```

- **Voices** (`Shared/VoiceCatalog.swift`): 20 SoftVoice personalities
  (ids 0–19, Colossus is 11), listed only when `tibase32.dll` +
  `tieng32.dll` are imported and visible; 20 Spanish personalities when
  `TISPAN32.DLL` is imported and the setting is on; SmoothTalker when
  `engine.bin` is imported; otherwise one placeholder voice. Identifiers
  are stable forever (`nz.charlie.classictts.voice.softvoice-en-11-colossus`,
  `nz.charlie.classictts.voice.smoothtalker`, …) because VoiceOver remembers
  them. English voices list en-US first plus en-NZ/en-AU/en-GB/en as
  supported, so they appear in an en-NZ rotor.
- **Import** (`Shared/EngineFileStore.swift`): files are copied (never
  moved) into the App Group container atomically, after validation —
  filename slot, size bounds, and for DLLs a real 32-bit x86 PE check (MZ
  header, PE signature, machine type i386); a DLL renamed to `engine.bin`
  (or a zip, or an ELF) is refused. A SHA-256 manifest (`manifest.json`)
  records original filename, size, hash and import date; Diagnostics
  re-verifies the hashes.
- **Rate, pitch, volume** (`Shared/SSMLText.swift`,
  `Shared/ProsodyMapping.swift`): SSML prosody multipliers (and volume as
  named level, percent, or dB) map to engine-native controls first, then a
  residual WSOLA time-stretch (`Shared/TimeStretch.swift`) covers what the
  engine cannot reach — SmoothTalker tops out near 1.39× (measured), so 3× is roughly
  engine 1.39× + 2.16× stretch. Pitch is log-mapped onto SmoothTalker's
  measured 52–154 Hz steps. SoftVoice's native rate (20–500 words/min,
  150 default) reaches about 3× on its own. Volume is digital gain with headroom; Colossus, which
  renders hot, has a per-voice trim. Total rate is clamped to 0.4×–4.5×.
- **Chunking, streaming, cancel**: text is split on SSML breaks, then into
  sentence chunks (≤200 characters for SmoothTalker, under its 255 limit;
  ≤220 for SoftVoice), with a smaller first chunk (≤80) so speech starts
  quickly. The first chunk renders immediately; the rest stream from a
  serial queue, at most ~20 s ahead. Cancel bumps a generation counter,
  clears pending audio, and sets the engine cancel flag; after a cancel,
  guest fault or timeout the engine instance is destroyed and rebuilt on
  next use, because emulated state cannot be trusted. The render block
  only copies samples.
- **Never silent, loudly logged**: every refusal, missing file, fault and
  cancel goes to os_log (subsystem `nz.charlie.classictts`; categories app,
  extension, renderer, files) and the last error is mirrored into the app's
  Diagnostics. Synthesised text and file contents are never logged.
- **Guest code is untrusted**: imported files are size-capped and
  header-checked before loading; the harness services a fixed import-stub
  table (no file/network syscalls) and runs the guest in the interpreter,
  so guest code never executes natively.

## Unicorn: interpreter build, and the GPL

Upstream Unicorn 2.x ships only JIT TCG backends — QEMU's tiny code
interpreter was stripped — and iOS forbids JIT/executable anonymous memory
in apps and speech extensions. A stock Unicorn build would compile and
install, then die on first speech. `scripts/build-unicorn-ios.sh` therefore
builds a pinned no-JIT fork, **1rhino2/unicorn-tci** (Unicorn 2.1.4 +
Naville's `feature/tci` commits restoring `tcg/tci.c`), with
`-DUNICORN_INTERPRETER=on`, x86 guest only, as a static library for iOS
arm64. The script verifies the tarball SHA-256, refuses to proceed if the
source has no interpreter option or QEMU's configure does not report
"interpreter yes", and checks the finished archive exports `uc_open`,
contains TCI symbols, and is arm64. Output: `engine-lib/libunicorn.a`,
`engine-lib/include/unicorn/*.h`, `engine-lib/COPYING.unicorn`,
`engine-lib/UNICORN-VERSION.txt`. Source is fetched, never vendored.
`CLASSIC_UNICORN_TARGET=host scripts/build-unicorn-ios.sh` makes a native
build for local validation/smoke tests only.

Unicorn is GPL-2.0, so the combined app is GPL: see `COPYING` (licence
text, bundled in the app) and `NOTICE` (attribution). Corresponding source
is this repository, including the fetch/build script; tag releases to match
IPA builds. AltStore/Sideloadly distribution is fine. App Store
distribution is uncertain (GPL vs Apple's terms, and Guideline 2.5.2/4.7
scope for executing a user-imported DLL) and is not a goal. The user's
imported engine files are not part of the distributed work and remain
their owners' property. Before any public release, send SoftVoice, Inc. a
polite permission/enquiry letter about a free accessibility app that ships
no engine files.

## Building

CI (`.github/workflows/build.yml`, macOS runner) is the reference build:
ship-empty guard → host tests → build Unicorn → XcodeGen → unsigned build →
ad-hoc entitlements → IPA + SHA-256, with the xcodebuild log uploaded as a
separate artifact. Artifacts: **ClassicTTS-ipa**
(`ClassicTTS-1.0.0-unsigned.ipa` + `.sha256`) and **xcodebuild-log**.

Locally (macOS with Xcode):

```sh
scripts/build-unicorn-ios.sh   # engine-lib/libunicorn.a + headers
brew install xcodegen
xcodegen generate
open ClassicTTS.xcodeproj
```

Host tests (catalogue, chunking, prosody/volume mapping, SSML, WSOLA,
import validation — synthetic PE bytes only, no proprietary files):

```sh
xcrun swiftc -O Shared/ClassicLog.swift Shared/AppGroup.swift \
  Shared/EngineFileStore.swift Shared/VoiceCatalog.swift \
  Shared/TextChunker.swift Shared/ProsodyMapping.swift \
  Shared/SSMLText.swift Shared/TimeStretch.swift \
  Tests/mapping_test/main.swift -o mapping_test && ./mapping_test
```

## Layout

```
project.yml                  XcodeGen: host app + speech extension, iOS 16
.github/workflows/build.yml  CI: guards, tests, Unicorn, unsigned IPA
COPYING                      GPL-2.0 licence text (bundled in the app)
NOTICE                       Unicorn/TCI attribution, ship-empty statement
App/                         SwiftUI import screen, preview player, Info.plist
Extension/                   AVSpeechSynthesisProviderAudioUnit + factory
Shared/                      catalogue, import store, settings/keychain,
                             SSML, chunker, prosody, WSOLA, renderer, logging
Engine/include/              classic_engine.h C API + Swift module map
Engine/*.c                   Unicorn harness (SoftVoice + SmoothTalker)
scripts/build-unicorn-ios.sh pinned TCI Unicorn build (see above)
Tests/mapping_test/          host-side checks run by CI
```

## Known risks and calibration TODOs

- **Interpreter performance on device is the main unknown.** Linux spike
  numbers were JIT (SoftVoice ≈17.7× real time, SmoothTalker ≈7.3×); the
  TCI interpreter is roughly an order of magnitude slower, so SmoothTalker
  at high VoiceOver rates may be near real time. Measure first-audio
  latency and sustained rate on Charlie's iPhone before promising either.
  The TCI fork is far less exercised than upstream's JIT backends — it is
  pinned and checksum-verified, but it is still a small fork; treat its
  provenance as a deliberate, documented choice (see NOTICE).
- **SmoothTalker calibration is partly interpolated**: rate/pitch
  endpoints and defaults (index 5) are measured by the harness port;
  middle rate-table values in `ProsodyMapping.swift` are geometric
  interpolation marked TODO(calibration). Measure a fixed sentence at
  each index 0–9 and replace them; do not tune by guesswork.
- **Voice-list refresh** after import depends on when iOS re-queries
  `speechVoices`; the app tells Charlie to reopen the Voices screen or
  toggle VoiceOver if needed. Verify on device.
- **Sideloadly** behaviour (renamed vs dropped App Group, keychain sharing)
  needs confirming on Charlie's actual install; the resolver tries renamed
  groups first, then detects and explains.
- Spanish voices, gender metadata for ambiguous personalities, and WSOLA
  constants are to be confirmed by ear with Charlie.
- Extension memory budget: guest RAM + Unicorn + ≤20 s pending audio is
  designed to stay well under 50 MB; verify with Instruments on device.

Builds: the "Build unsigned IPA" workflow produces the ClassicTTS-ipa artifact.
