// Classic TTS: text -> 22,050 Hz mono Float32, via the C engine API.
// One engine instance per kind, serialised through one lock (the emulated
// engines are not thread-safe), mirroring JoyBringer's SpeechRenderer.
// Links against the Engine/ harness (classic_engine.h), which runs the
// user's imported files under Unicorn in interpreter mode.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import AVFoundation
import Foundation
import ClassicEngine

public final class SpeechRenderer {
    public static let shared = SpeechRenderer()
    public static let sampleRate: Double = 22050

    private let lock = NSLock()
    private let errorLock = NSLock()
    /// Hard cap on one chunk's audio (~60 s at the output rate) so a runaway
    /// guest cannot balloon the extension's memory.
    static let maxSamplesPerChunk = 22050 * 60
    private var softVoice: OpaquePointer?
    private var smoothTalker: OpaquePointer?
    private var loadedSoftVoiceLanguage: String?
    /// Last failure, for diagnostics. Never contains file contents.
    public var lastError: String? {
        get { errorLock.lock(); defer { errorLock.unlock() }; return storedLastError }
        set {
            errorLock.lock(); storedLastError = newValue; errorLock.unlock()
            if let newValue { ClassicLog.error(newValue) }
        }
    }
    private var storedLastError: String?

    private init() {}

    /// Ask any running synthesis to stop (called from cancelSpeechRequest).
    public func cancel() {
        ClassicLog.notice("Cancel requested")
        // classic_cancel is documented thread-safe in classic_engine.h.
        if let softVoice { classic_cancel(softVoice) }
        if let smoothTalker { classic_cancel(smoothTalker) }
    }

    /// Render one chunk. rate/pitch are VoiceOver multipliers (1.0 = normal).
    public func render(_ text: String, voice: ClassicVoice,
                       rate: Double = 1.0, pitch: Double = 1.0,
                       volume: Double = 1.0,
                       settings: ClassicSettings = .shared) -> [Float] {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return [] }
        switch voice.engine {
        case .placeholder:
            // No engine files means no way to speak at all (there is no
            // bundled synth). Be loud in the log and diagnostics instead of
            // failing silently; the placeholder voice's name itself tells
            // Charlie to open the app and import.
            lastError = "No engine files imported or visible to this process, so Classic TTS cannot speak. Open the Classic TTS app and import tibase32.dll and tieng32.dll, or engine.bin. If you already imported them, this install may have no shared container (Sideloadly); reinstall with AltStore."
            return []
        case .softVoice(let personalityID, let language):
            var plan = ProsodyMapping.softVoicePlan(rate: rate, pitch: pitch,
                                                    maxStretch: settings.maxStretch,
                                                    volume: volume)
            plan.gain *= voice.gainTrim
            return synthesise(text: trimmed, kind: .softVoice,
                              personalityID: personalityID, language: language,
                              plan: plan, tone: false)
        case .smoothTalker:
            var plan = ProsodyMapping.smoothTalkerPlan(rate: rate, pitch: pitch,
                                                       maxStretch: settings.maxStretch,
                                                       volume: volume)
            plan.gain *= voice.gainTrim
            return synthesise(text: trimmed, kind: .smoothTalker,
                              personalityID: 0, language: nil,
                              plan: plan, tone: settings.smoothTalkerTone)
        }
    }

    public static func silence(ms: Int) -> [Float] {
        [Float](repeating: 0, count: max(0, Int(sampleRate * Double(ms) / 1000)))
    }

    private enum Kind { case softVoice, smoothTalker }

    private func synthesise(text: String, kind: Kind, personalityID: Int,
                            language: String?, plan: ProsodyPlan, tone: Bool) -> [Float] {
        lock.lock()
        defer { lock.unlock() }
        guard let engine = ensureEngine(kind: kind, language: language) else { return [] }

        var collected: [Float] = []
        var collectedRate: Double = Self.sampleRate
        // Box so the C callback can append without capturing Swift state.
        final class Box { var samples: [Float] = []; var rate: Double = 22050 }
        let box = Box()
        let callback: classic_pcm_callback = { userdata, samples, count, sampleRate in
            guard let userdata, let samples else { return 1 }
            let box = Unmanaged<Box>.fromOpaque(userdata).takeUnretainedValue()
            box.rate = Double(sampleRate)
            if box.samples.count + count > SpeechRenderer.maxSamplesPerChunk { return 1 }
            for i in 0..<count { box.samples.append(Float(samples[i]) / 32768.0) }
            return 0
        }

        func makeParams(languagePointer: UnsafePointer<CChar>?) -> classic_params {
            var params = classic_params()
            params.personality_id = Int32(personalityID)
            params.language = languagePointer
            params.rate_multiplier = plan.engineRate
            params.pitch_multiplier = plan.enginePitch
            params.volume = 1.0 // fixed engine level; volume is digital gain in the plan
            params.tone = tone ? 1 : 0
            return params
        }

        let status: classic_status
        if let language {
            status = language.withCString { lang in
                text.withCString { t in
                    var params = makeParams(languagePointer: lang)
                    return classic_synthesise(engine, t, &params, callback,
                                              Unmanaged.passUnretained(box).toOpaque())
                }
            }
        } else {
            status = text.withCString { t in
                var params = makeParams(languagePointer: nil)
                return classic_synthesise(engine, t, &params, callback,
                                          Unmanaged.passUnretained(box).toOpaque())
            }
        }

        guard status == CLASSIC_OK else {
            if status == CLASSIC_ERR_CANCELLED {
                // Normal VoiceOver behaviour, not an error. The harness
                // discards and rebuilds the guest on next use and keeps the
                // loaded files, so keep the instance: destroying it would
                // force a full reload after every cancel.
                ClassicLog.notice("Synthesis cancelled")
                return []
            }
            lastError = "Synthesis failed (status \(status.rawValue)): \(String(cString: classic_last_error(engine)))"
            // After a guest fault or timeout, emulated engine state cannot
            // be trusted. Destroy the whole instance so the next utterance
            // creates and loads a fresh one.
            switch kind {
            case .softVoice:
                classic_destroy(softVoice); softVoice = nil; loadedSoftVoiceLanguage = nil
            case .smoothTalker:
                classic_destroy(smoothTalker); smoothTalker = nil
            }
            return []
        }
        collected = box.samples
        collectedRate = box.rate
        if collectedRate != Self.sampleRate {
            collected = Self.resample(collected, from: collectedRate, to: Self.sampleRate)
        }
        if abs(plan.stretchFactor - 1.0) > 0.01 {
            collected = TimeStretch.stretch(collected, factor: plan.stretchFactor,
                                            sampleRate: Self.sampleRate)
        }
        if abs(plan.gain - 1.0) > 0.001 {
            collected = collected.map { max(-0.98, min(0.98, $0 * Float(plan.gain))) }
        }
        if collected.isEmpty {
            lastError = "The engine produced no audio for a \(text.count)-character chunk."
        }
        return collected
    }

    /// Create + load the engine for a kind, lazily, from imported files.
    /// Must be called with `lock` held.
    private func ensureEngine(kind: Kind, language: String?) -> OpaquePointer? {
        let store = EngineFileStore.shared
        switch kind {
        case .softVoice:
            let lang = language ?? "en"
            if let softVoice, loadedSoftVoiceLanguage == lang { return softVoice }
            guard store.isPresent(.softVoiceBase) else {
                lastError = "SoftVoice engine file tibase32.dll is not imported."
                return nil
            }
            let languageSlot: EngineSlot = lang == "es" ? .softVoiceSpanish : .softVoiceEnglish
            guard store.isPresent(languageSlot) else {
                lastError = "SoftVoice \(lang == "es" ? "Spanish" : "English") file is not imported."
                return nil
            }
            if softVoice == nil {
                var created: OpaquePointer?
                guard classic_create(CLASSIC_ENGINE_SOFTVOICE, &created) == CLASSIC_OK,
                      let created else {
                    lastError = "Could not create SoftVoice engine."
                    return nil
                }
                softVoice = created
            }
            guard let engine = softVoice else { return nil }
            let status = store.url(for: .softVoiceBase).path.withCString { base in
                store.url(for: languageSlot).path.withCString { langPath in
                    classic_load(engine, base, langPath)
                }
            }
            guard status == CLASSIC_OK else {
                lastError = String(cString: classic_last_error(engine))
                return nil
            }
            loadedSoftVoiceLanguage = lang
            return engine
        case .smoothTalker:
            if let smoothTalker { return smoothTalker }
            guard store.isPresent(.smoothTalkerImage) else {
                lastError = "SmoothTalker engine image is not imported."
                return nil
            }
            var created: OpaquePointer?
            guard classic_create(CLASSIC_ENGINE_SMOOTHTALKER, &created) == CLASSIC_OK,
                  let created else {
                lastError = "Could not create SmoothTalker engine."
                return nil
            }
            let status = store.url(for: .smoothTalkerImage).path.withCString { base in
                classic_load(created, base, nil)
            }
            guard status == CLASSIC_OK else {
                lastError = String(cString: classic_last_error(created))
                classic_destroy(created)
                return nil
            }
            smoothTalker = created
            return created
        }
    }

    static func resample(_ input: [Float], from src: Double, to dst: Double) -> [Float] {
        guard !input.isEmpty,
              let inFmt = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: src, channels: 1, interleaved: false),
              let outFmt = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: dst, channels: 1, interleaved: false),
              let conv = AVAudioConverter(from: inFmt, to: outFmt),
              let inBuf = AVAudioPCMBuffer(pcmFormat: inFmt, frameCapacity: AVAudioFrameCount(input.count))
        else { return input }
        inBuf.frameLength = AVAudioFrameCount(input.count)
        input.withUnsafeBufferPointer { p in
            inBuf.floatChannelData![0].update(from: p.baseAddress!, count: input.count)
        }
        let cap = AVAudioFrameCount(Double(input.count) * dst / src) + 1024
        guard let outBuf = AVAudioPCMBuffer(pcmFormat: outFmt, frameCapacity: cap) else { return input }
        var fed = false
        var err: NSError?
        let status = conv.convert(to: outBuf, error: &err) { _, outStatus in
            if fed {
                outStatus.pointee = .endOfStream
                return nil
            }
            fed = true
            outStatus.pointee = .haveData
            return inBuf
        }
        if status == .error { return input }
        return Array(UnsafeBufferPointer(start: outBuf.floatChannelData![0], count: Int(outBuf.frameLength)))
    }
}
