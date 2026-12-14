// Classic TTS settings, shared between app and extension through the App
// Group, mirrored through the shared keychain when there is no App Group
// (Sideloadly) — JoyBringer Voices' Settings pattern. Settings are small;
// engine files never travel this way.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public final class ClassicSettings {
    public static let shared = ClassicSettings()

    private let defaults: UserDefaults
    public let usingAppGroup: Bool

    private init() {
        if let group = AppGroup.current, let d = UserDefaults(suiteName: group.id) {
            defaults = d
            usingAppGroup = true
        } else {
            defaults = .standard
            usingAppGroup = false
        }
        defaults.register(defaults: [
            Keys.spanishEnabled: false,
            Keys.smoothTalkerTone: true,
            Keys.maxStretch: 3.0,
            Keys.previewRate: 1.0,
            Keys.previewVoice: VoiceCatalog.softVoiceID(personalityID: 11, language: "en"), // Colossus
        ])
    }

    enum Keys {
        static let spanishEnabled = "spanishEnabled"
        static let smoothTalkerTone = "smoothTalkerTone"
        static let maxStretch = "maxStretch"
        static let previewRate = "previewRate"
        static let previewVoice = "previewVoice"
    }

    /// The settings the extension needs, as one small keychain item.
    private struct Snapshot: Codable {
        var spanishEnabled: Bool?
        var smoothTalkerTone: Bool?
        var maxStretch: Double?
    }

    private var keychainSnapshot: Snapshot? {
        guard !usingAppGroup, let data = SharedKeychain.read("settings") else { return nil }
        return try? JSONDecoder().decode(Snapshot.self, from: data)
    }

    /// True when settings can reach the extension: App Group, or keychain fallback.
    public var sharingAvailable: Bool { usingAppGroup || SharedKeychain.isAvailable }

    private func mirrorToKeychain() {
        guard !usingAppGroup, SharedKeychain.isAvailable else { return }
        let snap = Snapshot(spanishEnabled: defaults.bool(forKey: Keys.spanishEnabled),
                            smoothTalkerTone: defaults.bool(forKey: Keys.smoothTalkerTone),
                            maxStretch: defaults.double(forKey: Keys.maxStretch))
        if let data = try? JSONEncoder().encode(snap) { SharedKeychain.write("settings", data) }
    }

    /// List the 20 Spanish SoftVoice personalities (needs tispan32.dll too).
    public var spanishEnabled: Bool {
        get { keychainSnapshot?.spanishEnabled ?? defaults.bool(forKey: Keys.spanishEnabled) }
        set { defaults.set(newValue, forKey: Keys.spanishEnabled); mirrorToKeychain() }
    }

    /// SmoothTalker tone control on/off.
    public var smoothTalkerTone: Bool {
        get { keychainSnapshot?.smoothTalkerTone ?? (defaults.object(forKey: Keys.smoothTalkerTone) == nil ? true : defaults.bool(forKey: Keys.smoothTalkerTone)) }
        set { defaults.set(newValue, forKey: Keys.smoothTalkerTone); mirrorToKeychain() }
    }

    /// Maximum residual WSOLA stretch factor (README sections 5–6).
    public var maxStretch: Double {
        get {
            let v = keychainSnapshot?.maxStretch ?? defaults.double(forKey: Keys.maxStretch)
            return v > 0 ? min(max(v, 1.0), 3.5) : 3.0
        }
        set { defaults.set(newValue, forKey: Keys.maxStretch); mirrorToKeychain() }
    }

    // App-only preview preferences; no need to mirror.
    public var previewRate: Double {
        get { defaults.double(forKey: Keys.previewRate) }
        set { defaults.set(newValue, forKey: Keys.previewRate) }
    }

    public var previewVoice: String {
        get { defaults.string(forKey: Keys.previewVoice) ?? VoiceCatalog.softVoiceID(personalityID: 11, language: "en") }
        set { defaults.set(newValue, forKey: Keys.previewVoice) }
    }
}
