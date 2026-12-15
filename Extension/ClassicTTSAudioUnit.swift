// Classic TTS: the VoiceOver / Spoken Content voice provider.
// Structure mirrors JoyBringer Voices' audio unit: generation counter for
// cancel, first chunk rendered immediately, the rest streamed from a serial
// queue, render block only copies samples.
// Voices are listed only when their engine files are visible to this
// process; otherwise a single placeholder voice explains what to do.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import AVFoundation
import Foundation

public final class ClassicTTSAudioUnit: AVSpeechSynthesisProviderAudioUnit {
    private var outputBus: AUAudioUnitBus
    private var busArray: AUAudioUnitBusArray!

    // Audio waiting to be played. Guarded by `stateLock`.
    private let stateLock = NSLock()
    private var pending: [Float] = []
    private var readIndex = 0
    private var finished = true
    private var generation = 0
    private var requestCount = 0

    private let workQueue = DispatchQueue(label: "nz.charlie.classictts.synth", qos: .userInitiated)
    private var lastStatusSave = Date.distantPast
    private var lastStatusKey = ""
    /// Render at most ~20 s ahead; VoiceOver cancels constantly and audio
    /// rendered further ahead is usually thrown away (and costs memory).
    private static let maxPendingSamples = 22050 * 20

    @objc public override init(componentDescription: AudioComponentDescription,
                               options: AudioComponentInstantiationOptions = []) throws {
        let format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: SpeechRenderer.sampleRate,
                                   channels: 1, interleaved: false)!
        outputBus = try AUAudioUnitBus(format: format)
        try super.init(componentDescription: componentDescription, options: options)
        busArray = AUAudioUnitBusArray(audioUnit: self, busType: .output, busses: [outputBus])
    }

    public override var outputBusses: AUAudioUnitBusArray { busArray }

    // MARK: Voices

    /// Only voices whose engine files this process can actually see.
    /// Listing must stay light: file-existence checks only, no engine load.
    public override var speechVoices: [AVSpeechSynthesisProviderVoice] {
        get {
            let store = EngineFileStore.shared
            let voices = VoiceCatalog.availableVoices(
                softVoiceEnglish: store.softVoiceEnglishReady,
                softVoiceSpanish: store.softVoiceSpanishReady,
                smoothTalker: store.smoothTalkerReady,
                spanishEnabled: ClassicSettings.shared.spanishEnabled)
            // Status heartbeat for the app's diagnostics, throttled:
            // speechVoices may be queried often and must stay light.
            let key = "\(voices.count)|\(store.softVoiceEnglishReady)|\(store.softVoiceSpanishReady)|\(store.smoothTalkerReady)|\(store.usingAppGroup)"
            if key != lastStatusKey || Date().timeIntervalSince(lastStatusSave) > 60 {
                lastStatusKey = key
                lastStatusSave = Date()
                var status = ExtensionStatus()
                status.channel = store.usingAppGroup ? "appGroup"
                    : (SharedKeychain.isAvailable ? "keychainOnly" : "none")
                status.voicesListed = voices.count
                status.softVoiceEnglishSeen = store.softVoiceEnglishReady
                status.softVoiceSpanishSeen = store.softVoiceSpanishReady
                status.smoothTalkerSeen = store.smoothTalkerReady
                status.appGroupID = store.appGroupID
                status.bundleID = Bundle.main.bundleIdentifier
                status.candidatesTried = AppGroup.gatheredCandidates()
                status.lastError = SpeechRenderer.shared.lastError
                ExtensionStatusStore.save(status)
                ClassicLog.notice("Listing \(voices.count) voice(s); SoftVoice English files \(store.softVoiceEnglishReady ? "seen" : "not seen"), SmoothTalker \(store.smoothTalkerReady ? "seen" : "not seen"), shared container \(store.usingAppGroup ? "yes" : "no")")
            }

            return voices.map { v in
                let voice = AVSpeechSynthesisProviderVoice(name: v.name, identifier: v.id,
                                                           primaryLanguages: [v.languages[0]],
                                                           supportedLanguages: v.languages)
                voice.gender = v.isFemale ? .female : .male
                voice.version = "1.0.0"
                return voice
            }
        }
        set {}
    }

    // MARK: Synthesis

    public override func synthesizeSpeechRequest(_ speechRequest: AVSpeechSynthesisProviderRequest) {
        let voice = VoiceCatalog.voice(id: speechRequest.voice.identifier)
        let ssml = SSMLText(speechRequest.ssmlRepresentation)
        ClassicLog.notice("Synthesis request: voice \(voice.id), \(ssml.plainText.count) characters, rate \(ssml.rate), pitch \(ssml.pitch), volume \(ssml.volume)")

        stateLock.lock()
        generation += 1
        let myGeneration = generation
        requestCount += 1
        let isFirstRequest = requestCount == 1
        pending.removeAll(keepingCapacity: true)
        readIndex = 0
        finished = false
        stateLock.unlock()

        // (text, pause) pieces, chunked to the engine's per-call cap.
        var pieces: [SpeechSegment] = []
        for seg in ssml.segments {
            // Small first chunk so speech starts quickly under the interpreter.
            let parts = TextChunker.chunks(seg.text, maxLength: voice.maxChunkLength,
                                           firstMaxLength: 80)
            for (i, p) in parts.enumerated() {
                pieces.append(SpeechSegment(text: p, pauseMs: i == parts.count - 1 ? seg.pauseMs : 0))
            }
            if parts.isEmpty && seg.pauseMs > 0 { pieces.append(SpeechSegment(text: "", pauseMs: seg.pauseMs)) }
        }
        if pieces.allSatisfy({ $0.text.isEmpty }) && isFirstRequest {
            // The Settings app previews a voice with an empty request.
            pieces = [SpeechSegment(text: "Hello! This is \(voice.name), from Classic TTS.", pauseMs: 0)]
        }

        let rate = ssml.rate
        let pitch = ssml.pitch
        let volume = ssml.volume
        let render: (SpeechSegment) -> [Float] = { piece in
            let speech = piece.text.isEmpty ? []
                : SpeechRenderer.shared.render(piece.text, voice: voice, rate: rate, pitch: pitch, volume: volume)
            let pause = piece.pauseMs > 0 ? SpeechRenderer.silence(ms: piece.pauseMs) : []
            if speech.isEmpty && !piece.text.isEmpty {
                // Never fail silently in the log/diagnostics, even though
                // without engine files there is nothing to speak with.
                ClassicLog.error("No audio rendered for a chunk of \(piece.text.count) characters with voice \(voice.id). Last error: \(SpeechRenderer.shared.lastError ?? "unknown")")
            }
            return speech + pause
        }

        // First chunk right away so speech starts without a gap, rest streamed.
        guard let first = pieces.first else {
            append(SpeechRenderer.silence(ms: 10), generation: myGeneration, done: true)
            return
        }
        let firstAudio = render(first)
        append(firstAudio.isEmpty ? SpeechRenderer.silence(ms: 10) : firstAudio,
               generation: myGeneration, done: pieces.count == 1)
        if pieces.count > 1 {
            let rest = Array(pieces.dropFirst())
            workQueue.async { [weak self] in
                for (i, piece) in rest.enumerated() {
                    guard let self, self.isCurrent(myGeneration) else { return }
                    self.waitForRoom(generation: myGeneration)
                    guard self.isCurrent(myGeneration) else { return }
                    self.append(render(piece), generation: myGeneration, done: i == rest.count - 1)
                }
            }
        }
    }

    /// Pause rendering while more than ~20 s of audio is already queued.
    private func waitForRoom(generation g: Int) {
        while isCurrent(g) {
            stateLock.lock()
            let queued = pending.count - readIndex
            stateLock.unlock()
            if queued < Self.maxPendingSamples { return }
            Thread.sleep(forTimeInterval: 0.05)
        }
    }

    private func isCurrent(_ g: Int) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return g == generation
    }

    private func append(_ samples: [Float], generation g: Int, done: Bool) {
        stateLock.lock()
        if g == generation {
            pending += samples
            if done { finished = true }
        }
        stateLock.unlock()
    }

    public override func cancelSpeechRequest() {
        ClassicLog.notice("Cancel speech request")
        stateLock.lock()
        generation += 1
        pending.removeAll(keepingCapacity: true)
        readIndex = 0
        finished = true
        stateLock.unlock()
        // Also stop the guest if it is mid-chunk; the harness discards the
        // guest context after a cancel (README section 7).
        SpeechRenderer.shared.cancel()
    }

    // MARK: Rendering

    public override var internalRenderBlock: AUInternalRenderBlock {
        return { [unowned self] actionFlags, _, frameCount, _, outputData, _, _ in
            let buffers = UnsafeMutableAudioBufferListPointer(outputData)
            guard let raw = buffers[0].mData else { return noErr }
            let out = raw.assumingMemoryBound(to: Float.self)
            let frames = Int(frameCount)

            self.stateLock.lock()
            let available = self.pending.count - self.readIndex
            let n = min(available, frames)
            if n > 0 {
                self.pending.withUnsafeBufferPointer { p in
                    out.update(from: p.baseAddress! + self.readIndex, count: n)
                }
                self.readIndex += n
            }
            let drained = self.readIndex >= self.pending.count
            if drained && self.finished {
                buffers[0].mDataByteSize = UInt32(n * MemoryLayout<Float>.size)
                actionFlags.pointee = .offlineUnitRenderAction_Complete
                self.pending.removeAll(keepingCapacity: true)
                self.readIndex = 0
            } else {
                // Still synthesising: pad with silence and keep going.
                if n < frames { (out + n).update(repeating: 0, count: frames - n) }
                buffers[0].mDataByteSize = UInt32(frames * MemoryLayout<Float>.size)
            }
            self.stateLock.unlock()
            return noErr
        }
    }
}
