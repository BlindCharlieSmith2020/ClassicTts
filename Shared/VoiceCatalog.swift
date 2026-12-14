// Classic TTS voice catalogue: 20 SoftVoice personalities (English, plus
// Spanish when its file is imported and the setting is on) and SmoothTalker.
// Voices are only listed when their engine files are actually imported and
// visible to this process; otherwise a single placeholder voice explains
// what to do. Identifiers are stable forever — VoiceOver remembers them.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum ClassicEngineKind: Equatable {
    case softVoice(personalityID: Int, language: String) // language: "en" or "es"
    case smoothTalker
    /// No engine files visible: placeholder that names the fix; cannot speak.
    case placeholder
}

public struct ClassicVoice: Identifiable, Equatable {
    public let id: String
    public let name: String
    public let engine: ClassicEngineKind
    public var isFemale = false
    public var languages: [String]
    public var summary: String = ""
    /// Per-voice loudness trim (linear). Colossus renders hot (near full
    /// scale in the spike), so it is pulled back; tune by ear.
    public var gainTrim: Double = 1.0

    /// Chunk cap for chunking (SmoothTalker: 255 engine limit, we stay
    /// under it at 200; SoftVoice harness accepts 1024, we chunk at 220
    /// so cancel lands promptly and first audio is quick).
    public var maxChunkLength: Int {
        switch engine {
        case .smoothTalker: return 200
        default: return 220
        }
    }
}

public enum VoiceCatalog {
    /// US-English engines, but list the other English locales as supported
    /// (JoyBringer pattern) so the voices appear in Charlie's en-NZ rotor.
    public static let englishLanguages = ["en-US", "en-NZ", "en-AU", "en-GB", "en"]
    public static let prefix = "nz.charlie.classictts.voice."
    public static let placeholderID = prefix + "placeholder"
    public static let smoothTalkerID = prefix + "smoothtalker"

    /// The 20 SoftVoice personalities, ids 0...19. Colossus is 11.
    public static let personalities: [(id: Int, name: String, slug: String, female: Bool)] = [
        (0, "Male", "male", false),
        (1, "Female", "female", true),
        (2, "Large Male", "large-male", false),
        (3, "Child", "child", false),
        (4, "Giant Male", "giant-male", false),
        (5, "Mellow Female", "mellow-female", true),
        (6, "Mellow Male", "mellow-male", false),
        (7, "Crisp Male", "crisp-male", false),
        (8, "The Fly", "the-fly", false),
        (9, "Robotoid", "robotoid", false),
        (10, "Martian", "martian", false),
        (11, "Colossus", "colossus", false),
        (12, "Fast Fred", "fast-fred", false),
        (13, "Old Woman", "old-woman", true),
        (14, "Munchkin", "munchkin", false),
        (15, "Troll", "troll", false),
        (16, "Nerd", "nerd", false),
        (17, "Milktoast", "milktoast", false),
        (18, "Tipsy", "tipsy", false),
        (19, "Choirboy", "choirboy", false),
    ]
    // Gender metadata for ambiguous personalities: confirm by ear with Charlie.

    public static func softVoiceID(personalityID: Int, language: String) -> String {
        let slug = personalities.first { $0.id == personalityID }?.slug ?? "\(personalityID)"
        return prefix + "softvoice-\(language)-\(String(format: "%02d", personalityID))-\(slug)"
    }

    public static func softVoiceVoices(language: String) -> [ClassicVoice] {
        personalities.map { p in
            ClassicVoice(
                id: softVoiceID(personalityID: p.id, language: language),
                name: language == "es" ? "SoftVoice \(p.name) (Spanish)" : "SoftVoice \(p.name)",
                engine: .softVoice(personalityID: p.id, language: language),
                isFemale: p.female,
                languages: language == "es" ? ["es", "es-ES", "es-MX"] : VoiceCatalog.englishLanguages,
                summary: "SoftVoice personality \(p.id), \(language == "es" ? "Spanish" : "English"). Runs from your imported engine files.",
                gainTrim: p.id == 11 ? 0.75 : 1.0)
        }
    }

    public static let smoothTalkerVoice = ClassicVoice(
        id: smoothTalkerID, name: "SmoothTalker", engine: .smoothTalker,
        languages: englishLanguages,
        summary: "First Byte SmoothTalker 3.5, the Dr Sbaitso voice. Runs from your imported engine image.")

    public static let placeholderVoice = ClassicVoice(
        id: placeholderID, name: "Classic TTS (import engine files)",
        engine: .placeholder, languages: englishLanguages,
        summary: "Open the Classic TTS app and import your SoftVoice or SmoothTalker files.")

    /// Voices to list, given which engine files this process can see.
    /// Pure function of its inputs so it can be host-tested.
    public static func availableVoices(softVoiceEnglish: Bool,
                                       softVoiceSpanish: Bool,
                                       smoothTalker: Bool,
                                       spanishEnabled: Bool) -> [ClassicVoice] {
        var out: [ClassicVoice] = []
        if softVoiceEnglish { out += softVoiceVoices(language: "en") }
        if softVoiceSpanish && spanishEnabled { out += softVoiceVoices(language: "es") }
        if smoothTalker { out.append(smoothTalkerVoice) }
        return out.isEmpty ? [placeholderVoice] : out
    }

    /// Resolve a requested identifier. Unknown ids fall back to the
    /// placeholder rather than crashing or going silent.
    public static func voice(id: String) -> ClassicVoice {
        if id == smoothTalkerID { return smoothTalkerVoice }
        for language in ["en", "es"] {
            if let v = softVoiceVoices(language: language).first(where: { $0.id == id }) { return v }
        }
        return placeholderVoice
    }
}
