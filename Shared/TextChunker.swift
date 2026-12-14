// Classic TTS: split text into engine-sized chunks.
// Sentence-sized chunks let speech start quickly and let cancel land between
// chunks. Caps: SmoothTalker has a hard 255-character engine limit, so we
// chunk it at 200; SoftVoice's limit is TODO-confirm, 220 for now (the same
// cap JoyBringer uses). Adapted from JoyBringer's SpeechRenderer.chunks.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum TextChunker {
    /// Chunk with a smaller first piece, so first audio starts quickly even
    /// when the interpreter is slow; the rest use the full engine cap.
    public static func chunks(_ text: String, maxLength: Int, firstMaxLength: Int) -> [String] {
        let all = chunks(text, maxLength: maxLength)
        guard let first = all.first, first.count > firstMaxLength else { return all }
        // Re-split just the first chunk at a clause/space boundary.
        let head = chunks(first, maxLength: firstMaxLength)
        guard head.count > 1 else { return all }
        return head + Array(all.dropFirst())
    }

    public static func chunks(_ text: String, maxLength: Int = 220) -> [String] {
        var out: [String] = []
        var current = ""
        for ch in text {
            current.append(ch)
            let end = ".!?;\n".contains(ch)
            if (end && current.count > 40) || (current.count >= maxLength && ch == " ") {
                appendTrimmed(current, to: &out)
                current = ""
            }
            // A single word longer than the cap (URL, hash): hard-split so we
            // never hand the engine more than it accepts.
            if current.count >= maxLength {
                appendTrimmed(current, to: &out)
                current = ""
            }
        }
        appendTrimmed(current, to: &out)
        return out
    }

    private static func appendTrimmed(_ s: String, to out: inout [String]) {
        let t = s.trimmingCharacters(in: .whitespacesAndNewlines)
        if !t.isEmpty { out.append(t) }
    }
}
