// Classic TTS: in-app voice preview.
// Renders through the same SpeechRenderer the VoiceOver extension uses, so
// if a test speaks here, the imported files load and synthesise. (Whether
// VoiceOver can also see the files depends on the shared container — the
// Diagnostics section says which.) Pattern follows JoyBringer Voices.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import AVFoundation
import Combine
import Foundation

final class PreviewPlayer: ObservableObject {
    @Published var isSpeaking = false
    /// Called on the main queue with a spoken-friendly result line.
    var onResult: ((String) -> Void)?

    private let engine = AVAudioEngine()
    private let node = AVAudioPlayerNode()
    private let format = AVAudioFormat(commonFormat: .pcmFormatFloat32,
                                       sampleRate: SpeechRenderer.sampleRate,
                                       channels: 1, interleaved: false)!
    private let queue = DispatchQueue(label: "nz.charlie.classictts.preview", qos: .userInitiated)
    private var token = 0

    init() {
        engine.attach(node)
        engine.connect(node, to: engine.mainMixerNode, format: format)
    }

    func speak(_ text: String, voice: ClassicVoice, rate: Double = 1.0) {
        stop()
        token += 1
        let myToken = token
        isSpeaking = true
        queue.async { [weak self] in
            guard let self else { return }
            var samples: [Float] = []
            for chunk in TextChunker.chunks(text, maxLength: voice.maxChunkLength) {
                samples += SpeechRenderer.shared.render(chunk, voice: voice, rate: rate)
                samples += SpeechRenderer.silence(ms: 120)
            }
            DispatchQueue.main.async {
                guard myToken == self.token else { return }
                if samples.isEmpty {
                    self.isSpeaking = false
                    let why = SpeechRenderer.shared.lastError ?? "The engine produced no audio."
                    ClassicLog.error("Preview failed for \(voice.name): \(why)")
                    self.onResult?("\(voice.name) test failed. \(why)")
                } else {
                    self.play(samples, token: myToken, voiceName: voice.name)
                }
            }
        }
    }

    private func play(_ samples: [Float], token myToken: Int, voiceName: String) {
        guard let buffer = AVAudioPCMBuffer(pcmFormat: format,
                                            frameCapacity: AVAudioFrameCount(samples.count)) else {
            isSpeaking = false
            onResult?("\(voiceName) test failed. Could not allocate an audio buffer.")
            return
        }
        buffer.frameLength = AVAudioFrameCount(samples.count)
        samples.withUnsafeBufferPointer { p in
            buffer.floatChannelData![0].update(from: p.baseAddress!, count: samples.count)
        }
        do {
            let session = AVAudioSession.sharedInstance()
            try session.setCategory(.playback, mode: .spokenAudio, options: [.duckOthers])
            try session.setActive(true)
            if !engine.isRunning { try engine.start() }
        } catch {
            isSpeaking = false
            onResult?("\(voiceName) test failed. Audio session error: \(error.localizedDescription)")
            return
        }
        node.scheduleBuffer(buffer, at: nil, options: [.interrupts]) { [weak self] in
            DispatchQueue.main.async {
                guard let self, myToken == self.token else { return }
                self.isSpeaking = false
                self.onResult?("\(voiceName) test finished.")
            }
        }
        node.play()
    }

    func stop() {
        token += 1
        node.stop()
        SpeechRenderer.shared.cancel()
        isSpeaking = false
    }
}
