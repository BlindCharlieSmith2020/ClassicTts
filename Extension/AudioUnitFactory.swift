// Classic TTS: principal class of the speech extension.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import AVFoundation
import CoreAudioKit

/// Principal class of the extension. The system asks it for the audio unit.
public final class AudioUnitFactory: NSObject, AUAudioUnitFactory {
    public func beginRequest(with context: NSExtensionContext) {}

    @objc public func createAudioUnit(with componentDescription: AudioComponentDescription) throws -> AUAudioUnit {
        try ClassicTTSAudioUnit(componentDescription: componentDescription, options: [])
    }
}
