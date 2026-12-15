// Host-side checks for the pure Shared/ logic: catalogue, chunking,
// prosody mapping, SSML parsing. Run by .github/workflows/build.yml with
// swiftc, the way JoyBringer runs its letter-spelling test.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

var failures = 0
func check(_ condition: Bool, _ label: String) {
    if !condition {
        failures += 1
        print("FAIL: \(label)")
    }
}

// Catalogue: 20 personalities, Colossus is id 11.
check(VoiceCatalog.personalities.count == 20, "20 SoftVoice personalities")
check(VoiceCatalog.personalities[11].name == "Colossus", "Colossus is id 11")
check(VoiceCatalog.softVoiceID(personalityID: 11, language: "en")
        == "nz.charlie.classictts.voice.softvoice-en-11-colossus", "Colossus identifier stable")

// Availability: nothing imported -> placeholder only.
let empty = VoiceCatalog.availableVoices(softVoiceEnglish: false, softVoiceSpanish: false,
                                         smoothTalker: false, spanishEnabled: true)
check(empty.count == 1 && empty[0].id == VoiceCatalog.placeholderID, "empty state is placeholder")

// English + SmoothTalker, Spanish files present but setting off.
let some = VoiceCatalog.availableVoices(softVoiceEnglish: true, softVoiceSpanish: true,
                                        smoothTalker: true, spanishEnabled: false)
check(some.count == 21, "20 EN + SmoothTalker, ES gated by setting")
let withSpanish = VoiceCatalog.availableVoices(softVoiceEnglish: true, softVoiceSpanish: true,
                                               smoothTalker: true, spanishEnabled: true)
check(withSpanish.count == 41, "20 EN + 20 ES + SmoothTalker")

// Chunking respects caps, including a single over-long word.
let long = String(repeating: "word ", count: 200)
check(TextChunker.chunks(long, maxLength: 200).allSatisfy { $0.count <= 200 },
      "SmoothTalker chunks within 200")
let url = String(repeating: "a", count: 600)
check(TextChunker.chunks(url, maxLength: 200).allSatisfy { $0.count <= 200 },
      "over-long word hard-split within cap")
check(TextChunker.chunks("Hello world. How are you?", maxLength: 220).count >= 1,
      "short text chunks")

// SmoothTalker mapping: engine first (max ~1.39x), stretch the residual.
let fast = ProsodyMapping.smoothTalkerPlan(rate: 3.0, pitch: 1.0, maxStretch: 3.0)
check(fast.engineRate <= 1.39, "SmoothTalker engine rate within measured native range")
check(abs(fast.engineRate * fast.stretchFactor - 3.0) < 0.01, "engine x stretch = requested 3x")
let normal = ProsodyMapping.smoothTalkerPlan(rate: 1.0, pitch: 1.0, maxStretch: 3.0)
check(abs(normal.stretchFactor - 1.0) < 0.01, "1x needs no stretch")
let capped = ProsodyMapping.smoothTalkerPlan(rate: 4.5, pitch: 1.0, maxStretch: 2.0)
check(capped.stretchFactor <= 2.0, "stretch respects maxStretch setting")

// Pitch mapping stays inside 52–154 Hz.
for index in 0...9 {
    let hz = ProsodyMapping.pitchHz(forSmoothTalkerIndex: index)
    check(hz >= 50 && hz <= 155, "pitch index \(index) within measured 52-154 Hz")
}

// SoftVoice mapping: native range first, stretch residual.
let sv = ProsodyMapping.softVoicePlan(rate: 3.0, pitch: 1.0, maxStretch: 3.0)
check(abs(sv.engineRate * sv.stretchFactor - 3.0) < 0.01, "SoftVoice engine x stretch = 3x")

// SSML parsing.
let ssml = SSMLText("<speak><prosody rate=\"150%\" pitch=\"high\">Hello there.</prosody><break time=\"300ms\"/>Bye.</speak>")
check(abs(ssml.rate - 1.5) < 0.001, "SSML rate percent parsed")
check(ssml.segments.count == 2, "SSML break splits segments")
check(ssml.segments[0].pauseMs == 300, "SSML break duration parsed")

// Volume mapping: SSML prosody volume -> digital gain.
check(abs(SSMLText("<speak><prosody volume=\"50%\">Hi</prosody></speak>").volume - 0.5) < 0.001,
      "SSML volume percent parsed")
check(SSMLText("<speak><prosody volume=\"silent\">Hi</prosody></speak>").volume == 0,
      "SSML volume silent parsed")
let dbVolume = SSMLText("<speak><prosody volume=\"-6dB\">Hi</prosody></speak>").volume
check(dbVolume > 0.49 && dbVolume < 0.51, "SSML volume -6dB is about half")
check(SSMLText("<speak>Hi</speak>").volume == 1.0, "SSML volume defaults to normal")
let quiet = ProsodyMapping.smoothTalkerPlan(rate: 1.0, pitch: 1.0, maxStretch: 3.0, volume: 0.5)
check(abs(quiet.gain - 0.475) < 0.001, "volume 0.5 maps to gain 0.475 with headroom")
let loudSV = ProsodyMapping.softVoicePlan(rate: 1.0, pitch: 1.0, maxStretch: 3.0, volume: 2.0)
check(loudSV.gain <= 0.95, "volume above 1 clamps, never boosts into clipping")

// Slow rates: engine slows natively, stretch stays near 1.
let slow = ProsodyMapping.smoothTalkerPlan(rate: 0.6, pitch: 1.0, maxStretch: 3.0)
check(abs(slow.engineRate * slow.stretchFactor - 0.6) < 0.05, "slow SmoothTalker rate honoured")
check(VoiceCatalog.voice(id: VoiceCatalog.softVoiceID(personalityID: 11, language: "en")).gainTrim < 1.0,
      "Colossus gain trim pulls the hot personality back")
check(VoiceCatalog.smoothTalkerVoice.languages.contains("en-NZ"),
      "SmoothTalker listed for en-NZ rotor")

// First chunk is small for low first-audio latency; caps still respected.
let paragraph = String(repeating: "This is a sentence with several words in it. ", count: 12)
let firstSmall = TextChunker.chunks(paragraph, maxLength: 200, firstMaxLength: 80)
check(firstSmall.count > 1 && firstSmall[0].count <= 80, "first chunk within 80 characters")
check(firstSmall.allSatisfy { $0.count <= 200 }, "all chunks within engine cap")

// WSOLA: 2x stretch roughly halves duration; 0.5x roughly doubles it.
let sine: [Float] = (0..<22050).map { Float(sin(Double($0) * 2 * Double.pi * 220 / 22050) * 0.5) }
let faster = TimeStretch.stretch(sine, factor: 2.0)
check(abs(Double(faster.count) / Double(sine.count) - 0.5) < 0.08, "WSOLA 2x halves duration")
let slower = TimeStretch.stretch(sine, factor: 0.5)
check(abs(Double(slower.count) / Double(sine.count) - 2.0) < 0.15, "WSOLA 0.5x doubles duration")
check(TimeStretch.stretch(sine, factor: 1.0).count == sine.count, "WSOLA 1x is identity")
check(faster.allSatisfy { abs($0) <= 0.99 }, "WSOLA output never clips")

// Import validation: synthetic PE files only — no proprietary files in tests.
func syntheticPE(machine: UInt16, totalBytes: Int) -> Data {
    var data = Data(repeating: 0, count: totalBytes)
    data[0] = 0x4D; data[1] = 0x5A // MZ
    let peOffset = 0x80
    data[0x3C] = UInt8(peOffset & 0xFF)
    data[peOffset] = 0x50; data[peOffset + 1] = 0x45 // PE\0\0
    data[peOffset + 4] = UInt8(machine & 0xFF)
    data[peOffset + 5] = UInt8(machine >> 8)
    return data
}
check(EngineFileStore.isX86PE(syntheticPE(machine: 0x014C, totalBytes: 64 * 1024)),
      "synthetic i386 PE recognised")
check(!EngineFileStore.isX86PE(syntheticPE(machine: 0x8664, totalBytes: 64 * 1024)),
      "64-bit PE refused as not x86")
check(!EngineFileStore.isX86PE(Data("not a dll".utf8)), "text file is not a PE")
func validationFails(_ data: Data, _ slot: EngineSlot, _ name: String) -> Bool {
    do { try EngineFileStore.validate(data: data, slot: slot, filename: name); return false }
    catch { return true }
}
check(!validationFails(syntheticPE(machine: 0x014C, totalBytes: 80 * 1024), .softVoiceBase, "tibase32.dll"),
      "plausible tibase32.dll accepted")
check(validationFails(syntheticPE(machine: 0x014C, totalBytes: 1024), .softVoiceBase, "tibase32.dll"),
      "tiny DLL refused")
check(validationFails(Data(repeating: 0x41, count: 80 * 1024), .softVoiceEnglish, "tieng32.dll"),
      "non-PE tieng32.dll refused")
var syntheticImage = Data(repeating: 0x41, count: 650 * 1024)
syntheticImage.replaceSubrange(0..<4, with: Data("SBR1".utf8))
check(!validationFails(syntheticImage, .smoothTalkerImage, "engine.bin"),
      "plausible engine.bin (SBR1 header) accepted")
check(validationFails(Data(repeating: 0x41, count: 650 * 1024), .smoothTalkerImage, "engine.bin"),
      "engine.bin without SBR1 header refused")
check(validationFails(syntheticPE(machine: 0x014C, totalBytes: 650 * 1024), .smoothTalkerImage, "engine.bin"),
      "DLL renamed to engine.bin refused")
check(EngineSlot.slot(forFilename: "TISPAN32.DLL") == .softVoiceSpanish,
      "TISPAN32.DLL recognised case-insensitively")
check(EngineSlot.slot(forFilename: "st_engine.bin") == .smoothTalkerImage,
      "st_engine.bin recognised")
check(EngineSlot.slot(forFilename: "readme.txt") == nil, "unknown file has no slot")
check(EngineFileStore.sha256Hex(Data("abc".utf8))
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "SHA-256 of known input")


// App Group resolution under AltStore re-signing: the granted group is the
// built-in name plus the team id, and both bundle ids must derive it. This
// is the bug where the app saw imported files but the extension listed only
// the placeholder voice.
check(AppGroup.derivedGroups(bundleID: "nz.charlie.classictts")
        == ["group.nz.charlie.classictts"], "app bundle id derives built-in group")
check(AppGroup.derivedGroups(bundleID: "nz.charlie.classictts.64GWM8Q35C")
        == ["group.nz.charlie.classictts.64GWM8Q35C"], "AltStore app id derives suffixed group")
check(AppGroup.derivedGroups(bundleID: "nz.charlie.classictts.voices")
        == ["group.nz.charlie.classictts"], "extension bundle id derives built-in group")
check(AppGroup.derivedGroups(bundleID: "nz.charlie.classictts.voices.64GWM8Q35C").first
        == "group.nz.charlie.classictts.64GWM8Q35C", "AltStore extension id derives suffixed group first")
let altCandidates = AppGroup.candidates(
    profileGroups: ["group.nz.charlie.classictts.64GWM8Q35C"],
    infoPlistGroups: ["group.nz.charlie.classictts.64GWM8Q35C"],
    bundleID: "nz.charlie.classictts.voices.64GWM8Q35C")
check(altCandidates.first == "group.nz.charlie.classictts.64GWM8Q35C",
      "granted AltStore group is tried before the built-in name")
check(altCandidates.last == AppGroup.builtInName, "built-in group name is last resort")
let bareCandidates = AppGroup.candidates(profileGroups: [], infoPlistGroups: [],
                                         bundleID: "nz.charlie.classictts.voices.64GWM8Q35C")
check(bareCandidates.first == "group.nz.charlie.classictts.64GWM8Q35C",
      "extension with no profile or ALTAppGroups still derives the granted group")

if failures > 0 {
    print("\(failures) check(s) failed")
    exit(1)
}
print("mapping_test: all checks passed")
