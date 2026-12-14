// Classic TTS: minimal SSML reader for what VoiceOver sends.
// Mirrors JoyBringer Voices' SSMLText: keeps the text, honours <break>,
// reads <prosody rate/pitch> as multipliers (1.0 = normal).
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A piece of speech: some text, followed by an optional pause.
public struct SpeechSegment: Equatable {
    public var text: String
    public var pauseMs: Int
    public init(text: String, pauseMs: Int) {
        self.text = text
        self.pauseMs = pauseMs
    }
}

public struct SSMLText {
    public var segments: [SpeechSegment] = []
    public var rate: Double = 1.0
    public var pitch: Double = 1.0
    /// Linear volume 0...1 (1 = normal). VoiceOver usually controls volume
    /// itself, but Spoken Content / other clients may send prosody volume.
    public var volume: Double = 1.0

    public init(_ ssml: String) {
        rate = SSMLText.multiplier(attribute: "rate", in: ssml, named: [
            "x-slow": 0.5, "slow": 0.75, "medium": 1.0, "default": 1.0, "fast": 1.5, "x-fast": 2.0,
        ]) ?? 1.0
        pitch = SSMLText.multiplier(attribute: "pitch", in: ssml, named: [
            "x-low": 0.75, "low": 0.88, "medium": 1.0, "default": 1.0, "high": 1.12, "x-high": 1.25,
        ]) ?? 1.0
        volume = SSMLText.volumeValue(in: ssml) ?? 1.0
        segments = SSMLText.split(ssml)
    }

    public var plainText: String {
        segments.map(\.text).filter { !$0.isEmpty }.joined(separator: " ")
    }

    static func split(_ ssml: String) -> [SpeechSegment] {
        let ns = ssml as NSString
        guard let re = try? NSRegularExpression(pattern: #"<break\b([^>]*)>"#, options: [.caseInsensitive]) else {
            return [SpeechSegment(text: clean(ssml), pauseMs: 0)]
        }
        var out: [SpeechSegment] = []
        var last = 0
        for m in re.matches(in: ssml, range: NSRange(location: 0, length: ns.length)) {
            let chunk = ns.substring(with: NSRange(location: last, length: m.range.location - last))
            let attrs = ns.substring(with: m.range(at: 1))
            out.append(SpeechSegment(text: clean(chunk), pauseMs: breakMs(attrs)))
            last = m.range.location + m.range.length
        }
        out.append(SpeechSegment(text: clean(ns.substring(from: last)), pauseMs: 0))
        return out.filter { !$0.text.isEmpty || $0.pauseMs > 0 }
    }

    static func clean(_ s: String) -> String {
        var t = s.replacingOccurrences(of: "<[^>]*>", with: " ", options: .regularExpression)
        let entities = ["&lt;": "<", "&gt;": ">", "&quot;": "\"", "&apos;": "'", "&#39;": "'", "&nbsp;": " ", "&amp;": "&"]
        for (k, v) in entities { t = t.replacingOccurrences(of: k, with: v) }
        t = t.replacingOccurrences(of: #"\s+"#, with: " ", options: .regularExpression)
        return t.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static func attribute(_ name: String, in text: String) -> String? {
        guard let re = try? NSRegularExpression(pattern: name + #"\s*=\s*["']([^"']*)["']"#, options: [.caseInsensitive]),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              let r = Range(m.range(at: 1), in: text) else { return nil }
        return String(text[r]).trimmingCharacters(in: .whitespaces).lowercased()
    }

    static func breakMs(_ attrs: String) -> Int {
        func cap(_ v: Double) -> Int { max(0, min(Int(v), 3000)) }
        if let t = attribute("time", in: attrs) {
            if t.hasSuffix("ms"), let v = Double(t.dropLast(2)) { return cap(v) }
            if t.hasSuffix("s"), let v = Double(t.dropLast(1)) { return cap(v * 1000) }
            if let v = Double(t) { return cap(v) }
        }
        switch attribute("strength", in: attrs) {
        case "none": return 0
        case "x-weak": return 80
        case "weak": return 160
        case "strong": return 450
        case "x-strong": return 700
        default: return 300
        }
    }

    /// SSML prosody volume: named levels, percentages, or decibels
    /// ("-6dB", "+3dB" relative to normal). Returns linear 0...1.
    static func volumeValue(in ssml: String) -> Double? {
        guard let v = attribute("volume", in: ssml) else { return nil }
        let named: [String: Double] = [
            "silent": 0, "x-soft": 0.25, "soft": 0.5, "medium": 1.0,
            "default": 1.0, "loud": 1.0, "x-loud": 1.0,
        ]
        if let n = named[v] { return n }
        if v.hasSuffix("db"), let d = Double(v.dropLast(2)) {
            return min(1.0, max(0.0, pow(10.0, d / 20.0)))
        }
        if v.hasSuffix("%"), let d = Double(v.dropLast()) {
            if v.hasPrefix("+") || v.hasPrefix("-") { return min(1.0, max(0.0, 1 + d / 100)) }
            return min(1.0, max(0.0, d / 100))
        }
        if let d = Double(v) { return min(1.0, max(0.0, d)) }
        return nil
    }

    static func multiplier(attribute name: String, in ssml: String, named: [String: Double]) -> Double? {
        guard let v = attribute(name, in: ssml) else { return nil }
        if let n = named[v] { return n }
        if v.hasSuffix("%") {
            let body = v.dropLast()
            if body.hasPrefix("+") || body.hasPrefix("-"), let d = Double(body) { return max(0.1, 1 + d / 100) }
            if let d = Double(body) { return max(0.1, d / 100) }
        }
        if let d = Double(v) { return max(0.1, d) }
        return nil
    }
}
