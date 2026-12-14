// Classic TTS: loud, structured logging (os_log).
//
// A VoiceOver voice that fails silently is the worst failure mode there is,
// so every refusal, missing file, guest fault and cancel is logged at error
// or notice level under subsystem "nz.charlie.classictts". Charlie (or
// Charlotte) can read these in Console.app / `log stream --predicate
// 'subsystem == "nz.charlie.classictts"'`, and the app's Diagnostics section
// mirrors the last error as text. Never log synthesised text or file
// contents — voice id, character count and rates are enough.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
#if canImport(os)
import os
#endif

public enum ClassicLog {
    #if canImport(os)
    public static let app = Logger(subsystem: "nz.charlie.classictts", category: "app")
    public static let `extension` = Logger(subsystem: "nz.charlie.classictts", category: "extension")
    public static let renderer = Logger(subsystem: "nz.charlie.classictts", category: "renderer")
    public static let files = Logger(subsystem: "nz.charlie.classictts", category: "files")
    #endif

    public static func error(_ message: String) {
        #if canImport(os)
        renderer.error("\(message, privacy: .public)")
        #else
        FileHandle.standardError.write(Data("ClassicTTS error: \(message)\n".utf8))
        #endif
    }

    public static func notice(_ message: String) {
        #if canImport(os)
        renderer.notice("\(message, privacy: .public)")
        #endif
    }
}
