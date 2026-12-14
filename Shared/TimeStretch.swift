// Classic TTS: WSOLA time-stretch (pitch-preserving speed change).
// Needed because SmoothTalker's native rate tops out at ~1.39x while
// VoiceOver users run 2–4x (README sections 5–6). WSOLA first; a phase
// vocoder is the fallback if repetition artefacts bother Charlie — the
// interface would not change. Runs on the synthesis queue, never on the
// real-time render thread.
// SKELETON: compact reference implementation, constants are starting points
// to tune by ear, and chunk-boundary tail handling is TODO.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum TimeStretch {
    /// Stretch mono Float32 samples. factor > 1 = faster (shorter),
    /// factor < 1 = slower (longer), 1 = unchanged.
    public static func stretch(_ input: [Float], factor: Double, sampleRate: Double = 22050) -> [Float] {
        let f = min(max(factor, 0.4), 3.5)
        guard abs(f - 1.0) > 0.01, input.count > 2048 else { return input }

        // TODO(tune): window ~24 ms, synthesis hop window/2, search ±8 ms.
        let window = max(256, Int(sampleRate * 0.024))
        let synthHop = window / 2
        let tolerance = Int(sampleRate * 0.008)
        let analysisHop = Double(synthHop) * f

        let hann: [Float] = (0..<window).map {
            0.5 - 0.5 * cos(2 * Float.pi * Float($0) / Float(window - 1))
        }

        var output: [Float] = []
        output.reserveCapacity(Int(Double(input.count) / f) + window)
        // Overlap-add accumulator for the current synthesis frame.
        var frame = [Float](repeating: 0, count: window)

        var analysisPos = 0.0
        var first = true
        while Int(analysisPos) + window + tolerance < input.count {
            var start = Int(analysisPos)
            if !first {
                // WSOLA: search near the nominal position for the segment
                // most similar to the natural continuation of the previous
                // frame (its second half), to avoid period doubling/cancelling.
                start = bestMatch(input: input, nominal: start,
                                  reference: frame, referenceOffset: synthHop,
                                  length: synthHop, tolerance: tolerance)
            }
            // Overlap-add: shift frame by synthHop, add windowed segment.
            if first {
                for i in 0..<window { frame[i] = input[start + i] * hann[i] }
                output += frame[0..<synthHop]
                first = false
            } else {
                var next = [Float](repeating: 0, count: window)
                for i in 0..<window {
                    let carried = i < synthHop ? frame[synthHop + i] : 0
                    next[i] = carried + input[start + i] * hann[i]
                }
                frame = next
                output += frame[0..<synthHop]
            }
            analysisPos += analysisHop
        }
        // Tail: flush the rest of the last frame.
        // TODO: carry this tail across chunks of one utterance instead of
        // flushing per chunk, to avoid clicks at joins (README section 6).
        output += frame[synthHop..<window]
        return normalise(output)
    }

    private static func bestMatch(input: [Float], nominal: Int, reference: [Float],
                                  referenceOffset: Int, length: Int, tolerance: Int) -> Int {
        var best = nominal
        var bestScore = -Float.greatestFiniteMagnitude
        let lo = max(0, nominal - tolerance)
        let hi = min(input.count - length, nominal + tolerance)
        guard lo <= hi else { return nominal }
        // Coarse-to-fine would be cheaper; brute force at 22 kHz mono is
        // still trivial next to emulation. TODO: profile in the extension.
        for candidate in lo...hi {
            var score: Float = 0
            for i in 0..<length {
                score += input[candidate + i] * reference[referenceOffset + i]
            }
            if score > bestScore { bestScore = score; best = candidate }
        }
        return best
    }

    private static func normalise(_ samples: [Float]) -> [Float] {
        let peak = samples.reduce(Float(0)) { max($0, abs($1)) }
        guard peak > 0.98 else { return samples }
        let scale = 0.98 / peak
        return samples.map { $0 * scale }
    }
}
