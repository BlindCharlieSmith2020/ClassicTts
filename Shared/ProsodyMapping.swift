// Classic TTS: VoiceOver rate/pitch multipliers -> engine parameters plus a
// residual time-stretch factor. Design rule (README section 5): use the
// engine's native control first, then WSOLA-stretch what it cannot reach.
// SmoothTalker's native rate tops out at ~1.39x default, so high VoiceOver
// rates are mostly stretch. SoftVoice's native range is TODO-confirm; the
// same normalised contract applies either way.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct ProsodyPlan: Equatable {
    /// Rate multiplier to ask the engine for (within its native range).
    public var engineRate: Double
    /// Pitch multiplier to ask the engine for.
    public var enginePitch: Double
    /// Residual WSOLA factor: >1 speeds up, <1 slows down, 1 = no stretch.
    public var stretchFactor: Double
    /// Digital gain after synthesis (loudness matching, clip-safe).
    public var gain: Double
}

public enum ProsodyMapping {
    /// Total rate band we will honour, engine + stretch combined.
    public static let minTotalRate = 0.4
    public static let maxTotalRate = 4.5
    public static let minPitch = 0.5
    public static let maxPitch = 2.0

    // SmoothTalker rate index -> speed relative to default (index 5).
    // Endpoints measured by the engine harness port: index 0 ~= 0.63x,
    // index 9 ~= 1.39x. Middle values are geometric interpolation between
    // the measured endpoints — TODO(calibration): measure a fixed sentence
    // at each index 0...9 and replace the interpolated values.
    public static let smoothTalkerRateTable: [Double] = [
        0.63, 0.69, 0.76, 0.83, 0.91, 1.00, 1.09, 1.18, 1.28, 1.39,
    ]
    public static let smoothTalkerDefaultRateIndex = 5

    // SmoothTalker pitch, measured median F0: index 0 ~= 52 Hz,
    // index 5 (default) ~= 91 Hz, index 9 ~= 154 Hz.
    public static let smoothTalkerMinPitchHz = 52.0
    public static let smoothTalkerMaxPitchHz = 154.0
    public static let smoothTalkerDefaultPitchIndex = 5

    public static func pitchHz(forSmoothTalkerIndex index: Int) -> Double {
        let i = Double(min(max(index, 0), 9)) / 9.0
        return smoothTalkerMinPitchHz * pow(smoothTalkerMaxPitchHz / smoothTalkerMinPitchHz, i)
    }

    public static func smoothTalkerPitchIndex(forMultiplier multiplier: Double) -> Int {
        let target = pitchHz(forSmoothTalkerIndex: smoothTalkerDefaultPitchIndex)
            * min(max(multiplier, minPitch), maxPitch)
        var best = 0
        var bestError = Double.greatestFiniteMagnitude
        for index in 0...9 {
            let error = abs(log(pitchHz(forSmoothTalkerIndex: index) / target))
            if error < bestError { bestError = error; best = index }
        }
        return best
    }

    /// Linear volume (0...1, 1 = normal) to digital gain. A small headroom
    /// factor keeps hot personalities (Colossus peaks near full scale in the
    /// spike samples) from clipping after WSOLA crossfades.
    public static func gain(forVolume volume: Double) -> Double {
        min(max(volume, 0.0), 1.0) * 0.95
    }

    /// Plan for SmoothTalker: nearest native rate at or below the request
    /// (so stretch only ever speeds up beyond the engine, except when even
    /// the slowest index is too fast), residual as stretch.
    public static func smoothTalkerPlan(rate: Double, pitch: Double, maxStretch: Double, volume: Double = 1.0) -> ProsodyPlan {
        let wanted = min(max(rate, minTotalRate), maxTotalRate)
        let table = smoothTalkerRateTable
        let engineRate = table.last(where: { $0 <= wanted }) ?? table[0]
        var stretch = wanted / engineRate
        stretch = min(max(stretch, 0.5), max(1.0, maxStretch))
        // Pitch is quantised to the engine's 10 steps; report the multiplier
        // that step actually gives so the harness stays in normalised units.
        let pitchIndex = smoothTalkerPitchIndex(forMultiplier: pitch)
        let enginePitch = pitchHz(forSmoothTalkerIndex: pitchIndex)
            / pitchHz(forSmoothTalkerIndex: smoothTalkerDefaultPitchIndex)
        // Volume is digital gain, not the engine's coarse volume control:
        // keep the engine at its fixed level (harness side) and scale here,
        // so quiet speech is not re-quantised by the 8-bit engine.
        return ProsodyPlan(engineRate: engineRate, enginePitch: enginePitch,
                           stretchFactor: stretch, gain: gain(forVolume: volume))
    }

    /// Plan for SoftVoice. Native rate is SVSetRate in words/min (20...500,
    /// 150 = default, linear in duration — measured by the harness port),
    /// so the engine alone reaches ~3.3x; we ask it for up to 3.0x and let
    /// WSOLA cover anything beyond. Note rate exactly 1.0 leaves each
    /// personality's preset rate alone in the harness (Fast Fred stays fast).
    public static func softVoicePlan(rate: Double, pitch: Double, maxStretch: Double,
                                     volume: Double = 1.0,
                                     nativeMaxRate: Double = 3.0,
                                     nativeMinRate: Double = 0.4) -> ProsodyPlan {
        let wanted = min(max(rate, minTotalRate), maxTotalRate)
        let engineRate = min(max(wanted, nativeMinRate), nativeMaxRate)
        var stretch = wanted / engineRate
        stretch = min(max(stretch, 0.5), max(1.0, maxStretch))
        return ProsodyPlan(engineRate: engineRate,
                           enginePitch: min(max(pitch, minPitch), maxPitch),
                           stretchFactor: stretch, gain: gain(forVolume: volume))
    }
}
