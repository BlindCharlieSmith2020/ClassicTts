// Classic TTS import screen.
// Charlie configures this by ear with VoiceOver: real headings for rotor
// navigation, every control labelled, status as text (never colour alone),
// and every result announced. Exact heading/button names are documented in
// README.md ("Charlie's test steps") — keep them in sync.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import ClassicEngine
import SwiftUI
import UIKit
import UniformTypeIdentifiers

struct ContentView: View {
    @State private var showingImporter = false
    @State private var statusMessage = ""
    @State private var refreshToken = 0
    @State private var spanishEnabled = ClassicSettings.shared.spanishEnabled
    @State private var smoothTalkerTone = ClassicSettings.shared.smoothTalkerTone
    @State private var maxStretch = ClassicSettings.shared.maxStretch
    @StateObject private var preview = PreviewPlayer()

    private var store: EngineFileStore { EngineFileStore.shared }

    var body: some View {
        NavigationView {
            List {
                Section(header: Text("Engine files").accessibilityAddTraits(.isHeader)) {
                    Text("Classic TTS ships empty. It contains no voices until you import your own engine files.")
                    ForEach(EngineSlot.allCases, id: \.rawValue) { slot in
                        VStack(alignment: .leading, spacing: 4) {
                            Text(store.statusLine(for: slot))
                            if store.isPresent(slot) {
                                Button("Remove \(slot.displayName)") {
                                    store.remove(slot)
                                    announce("\(slot.displayName) removed. Its voices will disappear from VoiceOver.")
                                }
                                .accessibilityHint("Deletes the imported copy from Classic TTS. Your original file is not touched.")
                            }
                        }
                    }
                    Button("Import engine files") { showingImporter = true }
                        .accessibilityHint("Opens the Files picker. Choose tibase32.dll and tieng32.dll for SoftVoice, TISPAN32.DLL for Spanish, or engine.bin for SmoothTalker. You can choose several files at once.")
                    Button("Check Files folder for engine files") { checkDocumentsFolder() }
                        .accessibilityHint("Looks in the Classic TTS folder in the Files app, under On My iPhone, and imports any engine files found there.")
                }

                Section(header: Text("How to import").accessibilityAddTraits(.isHeader)) {
                    Text("For SoftVoice, import tibase32.dll and tieng32.dll together. Both are required. TISPAN32.DLL is optional and adds the Spanish voices.")
                    Text("For SmoothTalker, import engine.bin. The names smoothtalker.bin and st_engine.bin are also accepted.")
                    Text("Get the files onto this iPhone however you like: AirDrop, iCloud Drive, or the Files app. Then tap Import engine files and choose them. Classic TTS copies them; it never moves or changes your originals, and it never downloads engine files.")
                    Text("Install Classic TTS with AltStore so VoiceOver can see the imported files. See the Diagnostics heading if the voices do not appear.")
                }

                if !store.extensionCanSeeFiles {
                    Section(header: Text("VoiceOver cannot see these files yet").accessibilityAddTraits(.isHeader)) {
                        Text("This install has no shared container, which usually means it was installed with Sideloadly. Files you import here will work for the test buttons in this app, but VoiceOver cannot see them, so the Classic TTS voices will not appear in VoiceOver speech settings.")
                        Text("To fix this, reinstall Classic TTS with AltStore, then import the engine files again in this app. Your settings carry over; the engine files do not, because they are too large to pass between the app and VoiceOver without a shared container.")
                    }
                }

                Section(header: Text("Voices").accessibilityAddTraits(.isHeader)) {
                    Text(voiceSummary)
                }

                Section(header: Text("Test a voice").accessibilityAddTraits(.isHeader)) {
                    Button("Test Colossus") {
                        preview.speak("This is the voice of Colossus, from Classic TTS.",
                                      voice: VoiceCatalog.voice(
                                        id: VoiceCatalog.softVoiceID(personalityID: 11, language: "en")))
                        announce("Testing Colossus.")
                    }
                    .disabled(!store.softVoiceEnglishReady || preview.isSpeaking)
                    .accessibilityHint(store.softVoiceEnglishReady
                        ? "Speaks a short sample with SoftVoice Colossus."
                        : "Unavailable until tibase32.dll and tieng32.dll are imported.")
                    Button("Test SmoothTalker") {
                        preview.speak("Hello Charlie, this is SmoothTalker, the voice of Doctor Sbaitso.",
                                      voice: VoiceCatalog.smoothTalkerVoice)
                        announce("Testing SmoothTalker.")
                    }
                    .disabled(!store.smoothTalkerReady || preview.isSpeaking)
                    .accessibilityHint(store.smoothTalkerReady
                        ? "Speaks a short sample with SmoothTalker."
                        : "Unavailable until engine.bin is imported.")
                    if preview.isSpeaking {
                        Button("Stop test") {
                            preview.stop()
                            announce("Test stopped.")
                        }
                    }
                }

                Section(header: Text("Settings").accessibilityAddTraits(.isHeader)) {
                    Toggle("List Spanish SoftVoice voices", isOn: $spanishEnabled)
                        .onChange(of: spanishEnabled) { newValue in
                            ClassicSettings.shared.spanishEnabled = newValue
                            announce(newValue
                                ? "Spanish SoftVoice voices will be listed, if TISPAN32.DLL is imported."
                                : "Spanish SoftVoice voices will not be listed.")
                        }
                        .accessibilityHint("Needs TISPAN32.DLL imported as well.")
                    Toggle("SmoothTalker tone", isOn: $smoothTalkerTone)
                        .onChange(of: smoothTalkerTone) { ClassicSettings.shared.smoothTalkerTone = $0 }
                    VStack(alignment: .leading) {
                        Text("Maximum SmoothTalker stretch: \(String(format: "%.1f", maxStretch)) times")
                        Slider(value: $maxStretch, in: 1.0...3.5, step: 0.5) { editing in
                            if !editing {
                                ClassicSettings.shared.maxStretch = maxStretch
                                announce("Maximum stretch set to \(String(format: "%.1f", maxStretch)) times.")
                            }
                        }
                        .accessibilityLabel("Maximum SmoothTalker stretch")
                        .accessibilityValue("\(String(format: "%.1f", maxStretch)) times")
                        .accessibilityHint("SmoothTalker's own fastest speed is about 1.39 times normal. Classic TTS stretches the audio further to reach fast VoiceOver rates. Lower this if fast speech sounds rough.")
                    }
                }

                Section(header: Text("Diagnostics").accessibilityAddTraits(.isHeader)) {
                    Text(diagnosticsSummary)
                        .font(.footnote)
                    Button("Copy diagnostics") {
                        UIPasteboard.general.string = diagnosticsSummary
                        announce("Diagnostics copied. You can paste them into a message.")
                    }
                    .accessibilityHint("Copies the diagnostics text above so you can send it to Charlotte.")
                }

                if !statusMessage.isEmpty {
                    Section(header: Text("Last result").accessibilityAddTraits(.isHeader)) {
                        Text(statusMessage)
                    }
                }

                Section(header: Text("About and licence").accessibilityAddTraits(.isHeader)) {
                    Text("Classic TTS runs your own SoftVoice and SmoothTalker engine files under the Unicorn CPU emulator, in interpreter mode with no JIT. Classic TTS and Unicorn are free software under the GNU General Public License version 2. The full licence and attribution are in the COPYING and NOTICE files bundled with the app, and the source is the Classic TTS repository.")
                    Text("SoftVoice is a product of SoftVoice, Inc. and SmoothTalker is a product of First Byte. Classic TTS ships with none of their files and claims no rights over yours.")
                }
            }
            .id(refreshToken)
            .navigationTitle("Classic TTS")
            // .item, not .data: iOS types .dll/.bin files outside public.data,
            // so a .data picker greys them out in Files. Allow everything and
            // let EngineFileStore validation refuse wrong files by name.
            .fileImporter(isPresented: $showingImporter,
                          allowedContentTypes: [.item],
                          allowsMultipleSelection: true) { result in
                handleImport(result)
            }
            .onOpenURL { url in
                handleImport(.success([url]))
            }
            .onAppear {
                preview.onResult = { message in announce(message) }
                let lines = store.importRecognisedFiles(fromFolder: documentsFolder)
                if !lines.isEmpty { announce(lines.joined(separator: " ")) }
                refreshToken += 1
            }
        }
        .navigationViewStyle(.stack)
    }

    private var documentsFolder: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
    }

    private var voiceSummary: String {
        var parts: [String] = []
        if store.softVoiceEnglishReady {
            parts.append("SoftVoice English is ready: 20 voices, including Colossus.")
        }
        if store.softVoiceSpanishReady {
            parts.append(spanishEnabled
                ? "SoftVoice Spanish is ready: 20 more voices."
                : "SoftVoice Spanish files are imported, but Spanish voices are turned off in Settings below.")
        }
        if store.smoothTalkerReady { parts.append("SmoothTalker is ready: 1 voice.") }
        if parts.isEmpty {
            return "No voices yet. Import tibase32.dll and tieng32.dll for the 20 SoftVoice voices, or engine.bin for SmoothTalker."
        }
        var summary = parts.joined(separator: " ")
        if store.extensionCanSeeFiles {
            summary += " To choose one, go to Settings, Accessibility, VoiceOver, Speech, then Voices, and look for SoftVoice Colossus or SmoothTalker. If the list has not refreshed, leave the Voices screen and open it again, or turn VoiceOver off and on."
        } else {
            summary += " VoiceOver cannot see these files in this install; see the heading VoiceOver cannot see these files yet."
        }
        return summary
    }

    private var diagnosticsSummary: String {
        var lines: [String] = []
        lines.append("Classic TTS diagnostics")
        lines.append(store.usingAppGroup
            ? "Shared container: \(store.appGroupID ?? "yes")"
            : "Shared container: none. This looks like a Sideloadly install, so VoiceOver cannot see imported engine files. Reinstall with AltStore.")
        lines.append("Settings sharing: \(ClassicSettings.shared.sharingAvailable ? "available" : "unavailable")")
        for slot in EngineSlot.allCases { lines.append(store.statusLine(for: slot)) }
        let problems = store.verifyManifest()
        lines.append(problems.isEmpty
            ? "Imported file hashes: all match their import records."
            : "Imported file problems: " + problems.joined(separator: " "))
        if let status = ExtensionStatusStore.load() {
            let when = DateFormatter.localizedString(from: status.updatedAt,
                                                     dateStyle: .medium, timeStyle: .medium)
            lines.append("VoiceOver extension last reported \(when): listed \(status.voicesListed) voices, channel \(status.channel), SoftVoice English files \(status.softVoiceEnglishSeen ? "seen" : "not seen"), SmoothTalker \(status.smoothTalkerSeen ? "seen" : "not seen").")
            lines.append("Extension shared container: \(status.appGroupID ?? "none resolved"). Extension bundle: \(status.bundleID ?? "unknown"). Groups it tried: \((status.candidatesTried ?? []).joined(separator: ", ")).")
            if let error = status.lastError { lines.append("Extension last error: \(error)") }
        } else {
            lines.append("VoiceOver extension has not reported yet. Open Settings, Accessibility, VoiceOver, Speech, Voices once, then come back here.")
        }
        if let error = SpeechRenderer.shared.lastError {
            lines.append("Renderer last error: \(error)")
        }
        lines.append("Engine version: \(String(cString: classic_version()))")
        return lines.joined(separator: "\n")
    }

    private func checkDocumentsFolder() {
        let lines = store.importRecognisedFiles(fromFolder: documentsFolder)
        announce(lines.isEmpty
            ? "No new engine files found in the Classic TTS folder in Files. Put tibase32.dll, tieng32.dll, TISPAN32.DLL or engine.bin there, under On My iPhone, Classic TTS, then try again. Or use the Import engine files button."
            : lines.joined(separator: " "))
        refreshToken += 1
    }

    private func handleImport(_ result: Result<[URL], Error>) {
        switch result {
        case .failure(let error):
            announce("Import failed: \(error.localizedDescription)")
        case .success(let urls):
            if urls.isEmpty {
                announce("No files were chosen, so nothing was imported.")
                break
            }
            var messages: [String] = []
            for url in urls {
                do {
                    let record = try store.importFile(at: url)
                    messages.append("\(record.originalFilename) imported.")
                } catch {
                    messages.append("\(error)")
                    ClassicLog.error("Import refused: \(error)")
                }
            }
            if (store.softVoiceEnglishReady || store.smoothTalkerReady) && !store.extensionCanSeeFiles {
                messages.append("Warning: VoiceOver cannot see these files in this install. Reinstall Classic TTS with AltStore.")
            } else if store.softVoiceEnglishReady || store.smoothTalkerReady {
                messages.append("Now choose a voice in Settings, Accessibility, VoiceOver, Speech, Voices.")
            }
            announce(messages.joined(separator: " "))
        }
        refreshToken += 1
    }

    private func announce(_ message: String) {
        statusMessage = message
        ClassicLog.notice(message)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
            UIAccessibility.post(notification: .announcement, argument: message)
        }
    }
}
