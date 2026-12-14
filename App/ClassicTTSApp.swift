// Classic TTS host app: import engine files, preview voices, settings.
// The voices themselves live in the speech extension; this app exists so
// Charlie can supply his own engine files (ship-empty model, README §3).
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI

@main
struct ClassicTTSApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
        }
    }
}
