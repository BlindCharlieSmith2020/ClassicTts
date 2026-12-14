// Classic TTS: where imported engine files live, and how they get there.
// Ship-empty model: the app contains no engine files; Charlie imports his
// own copies and they are copied into the App Group container so the speech
// extension can read them. Without an App Group (typical Sideloadly) files
// land in this process's private container, `extensionCanSeeFiles` is false,
// and the app must say so plainly (README.md section 4). Engine files are
// far too large for the keychain settings mirror — do not put them there.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
#if canImport(CryptoKit)
import CryptoKit
#endif

/// One importable engine file.
public enum EngineSlot: String, CaseIterable, Codable {
    case softVoiceBase      // tibase32.dll — required for any SoftVoice voice
    case softVoiceEnglish   // tieng32.dll
    case softVoiceSpanish   // tispan32.dll — optional
    case smoothTalkerImage  // engine.bin

    /// Canonical filename inside the container (lowercase, always).
    public var canonicalName: String {
        switch self {
        case .softVoiceBase: return "tibase32.dll"
        case .softVoiceEnglish: return "tieng32.dll"
        case .softVoiceSpanish: return "tispan32.dll"
        case .smoothTalkerImage: return "engine.bin"
        }
    }

    public var directoryName: String {
        switch self {
        case .smoothTalkerImage: return "smoothtalker"
        default: return "softvoice"
        }
    }

    /// Filenames the importer accepts for this slot (case-insensitive).
    public var acceptedNames: [String] {
        switch self {
        // st_engine.bin is the name the file carries in some add-on packages.
        case .smoothTalkerImage: return ["engine.bin", "smoothtalker.bin", "st_engine.bin"]
        default: return [canonicalName]
        }
    }

    public var displayName: String {
        switch self {
        case .softVoiceBase: return "SoftVoice engine (tibase32.dll)"
        case .softVoiceEnglish: return "SoftVoice English (tieng32.dll)"
        case .softVoiceSpanish: return "SoftVoice Spanish (tispan32.dll)"
        case .smoothTalkerImage: return "SmoothTalker engine image (engine.bin)"
        }
    }

    /// Generous size bounds. Real files are roughly 65–660 KB; anything
    /// tiny or huge is the wrong file and is refused before it is stored.
    public var maxBytes: Int { 4 * 1024 * 1024 }
    public var minBytes: Int {
        switch self {
        case .smoothTalkerImage: return 32 * 1024
        default: return 16 * 1024
        }
    }

    public var expectsPEHeader: Bool { self != .smoothTalkerImage }

    public static func slot(forFilename filename: String) -> EngineSlot? {
        let name = filename.lowercased()
        return allCases.first { $0.acceptedNames.contains(name) }
    }
}

public struct ImportedFile: Codable, Equatable {
    public var slot: EngineSlot
    public var originalFilename: String
    public var byteCount: Int
    public var sha256Hex: String
    public var importedAt: Date
}

public enum EngineImportError: Error, CustomStringConvertible {
    case unrecognisedFile(String)
    case tooLarge(String, Int)
    case tooSmall(String, Int)
    case badHeader(String)
    case wrongKind(String, String)
    case unreadable(String)

    public var description: String {
        switch self {
        case .unrecognisedFile(let name):
            return "\(name) is not a file Classic TTS knows. Expected tibase32.dll, tieng32.dll, tispan32.dll or engine.bin."
        case .tooLarge(let name, let bytes):
            return "\(name) is \(bytes) bytes, much larger than an engine file should be, so it was not imported."
        case .tooSmall(let name, let bytes):
            return "\(name) is only \(bytes) bytes, too small to be an engine file, so it was not imported. Check you picked the real file, not a shortcut or a text file with the same name."
        case .wrongKind(let name, let detail):
            return "\(name) \(detail), so it was not imported."
        case .badHeader(let name):
            return "\(name) does not look like a Windows DLL (no MZ header), so it was not imported."
        case .unreadable(let name):
            return "\(name) could not be read, so it was not imported."
        }
    }
}

public final class EngineFileStore {
    public static let shared = EngineFileStore()

    /// Root the files live under: App Group container if we have one,
    /// otherwise this process's private Application Support directory.
    public let rootURL: URL
    public let usingAppGroup: Bool
    public let appGroupID: String?

    /// True when files imported here are visible to the speech extension.
    public var extensionCanSeeFiles: Bool { usingAppGroup }

    public static var isExtension: Bool { Bundle.main.bundleURL.pathExtension == "appex" }

    private init() {
        if let group = AppGroup.current {
            rootURL = group.url
            usingAppGroup = true
            appGroupID = group.id
        } else {
            // Private fallback: preview works in the app, VoiceOver cannot
            // see these files. The UI must explain this (README section 4).
            let support = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
                ?? FileManager.default.temporaryDirectory
            rootURL = support.appendingPathComponent("ClassicTTS", isDirectory: true)
            usingAppGroup = false
            appGroupID = nil
        }
    }

    public func url(for slot: EngineSlot) -> URL {
        rootURL.appendingPathComponent("Engines", isDirectory: true)
            .appendingPathComponent(slot.directoryName, isDirectory: true)
            .appendingPathComponent(slot.canonicalName)
    }

    public func isPresent(_ slot: EngineSlot) -> Bool {
        FileManager.default.fileExists(atPath: url(for: slot).path)
    }

    public var softVoiceEnglishReady: Bool { isPresent(.softVoiceBase) && isPresent(.softVoiceEnglish) }
    public var softVoiceSpanishReady: Bool { isPresent(.softVoiceBase) && isPresent(.softVoiceSpanish) }
    public var smoothTalkerReady: Bool { isPresent(.smoothTalkerImage) }

    private var manifestURL: URL { rootURL.appendingPathComponent("Engines/manifest.json") }

    public func manifest() -> [ImportedFile] {
        guard let data = try? Data(contentsOf: manifestURL),
              let files = try? JSONDecoder().decode([ImportedFile].self, from: data) else { return [] }
        return files
    }

    private func saveManifest(_ files: [ImportedFile]) {
        let dir = manifestURL.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        if let data = try? JSONEncoder().encode(files) { try? data.write(to: manifestURL, options: .atomic) }
    }

    /// Validate file bytes for a slot. Pure; host-testable.
    /// Checks, in order: size bounds, then structure. DLLs must be real
    /// 32-bit x86 Windows PE files (MZ header, PE signature, machine type
    /// 0x014c) — a renamed text file or a 64-bit DLL is refused here with a
    /// spoken explanation instead of faulting inside the emulator later.
    /// The SmoothTalker image must carry its "SBR1" magic, and files that
    /// are clearly something else (a DLL, an ELF, a zip) are refused.
    public static func validate(data: Data, slot: EngineSlot, filename: String) throws {
        guard !data.isEmpty else { throw EngineImportError.unreadable(filename) }
        guard data.count <= slot.maxBytes else { throw EngineImportError.tooLarge(filename, data.count) }
        guard data.count >= slot.minBytes else { throw EngineImportError.tooSmall(filename, data.count) }
        if slot.expectsPEHeader {
            guard isX86PE(data) else { throw EngineImportError.badHeader(filename) }
        } else {
            if data.count >= 2, data[0] == 0x4D, data[1] == 0x5A {
                throw EngineImportError.wrongKind(filename, "looks like a Windows DLL, not a SmoothTalker engine image (engine.bin)")
            }
            if data.count >= 4, data[0] == 0x7F, data[1] == 0x45, data[2] == 0x4C, data[3] == 0x46 {
                throw EngineImportError.wrongKind(filename, "looks like a Linux program, not a SmoothTalker engine image (engine.bin)")
            }
            if data.count >= 2, data[0] == 0x50, data[1] == 0x4B {
                throw EngineImportError.wrongKind(filename, "looks like a zip archive; unzip it first and import engine.bin itself")
            }
            // The harness expects the add-on engine image format, which
            // starts with the magic "SBR1" (see classic_engine.h).
            guard data.count >= 4, data[0] == 0x53, data[1] == 0x42,
                  data[2] == 0x52, data[3] == 0x31 else {
                throw EngineImportError.wrongKind(filename, "does not start with the SBR1 header a SmoothTalker engine image should have; check it is the engine image from your SmoothTalker add-on")
            }
        }
    }

    /// True when `data` is a 32-bit x86 Windows PE image: "MZ", a PE
    /// signature at the header offset stored at 0x3c, machine type i386.
    public static func isX86PE(_ data: Data) -> Bool {
        guard data.count >= 0x40, data[0] == 0x4D, data[1] == 0x5A else { return false }
        let peOffset = Int(data[0x3C]) | Int(data[0x3D]) << 8 | Int(data[0x3E]) << 16 | Int(data[0x3F]) << 24
        guard peOffset > 0, peOffset + 6 <= data.count else { return false }
        guard data[peOffset] == 0x50, data[peOffset + 1] == 0x45,
              data[peOffset + 2] == 0, data[peOffset + 3] == 0 else { return false }
        let machine = Int(data[peOffset + 4]) | Int(data[peOffset + 5]) << 8
        return machine == 0x014C // IMAGE_FILE_MACHINE_I386
    }

    public static func sha256Hex(_ data: Data) -> String {
        #if canImport(CryptoKit)
        return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        #else
        return "" // Host-test fallback; iOS always has CryptoKit.
        #endif
    }

    /// Import one picked file: copy (never move) into the container,
    /// atomically, after validation. A failed import leaves any previous
    /// file for the slot untouched.
    @discardableResult
    public func importFile(at pickedURL: URL) throws -> ImportedFile {
        let filename = pickedURL.lastPathComponent
        guard let slot = EngineSlot.slot(forFilename: filename) else {
            throw EngineImportError.unrecognisedFile(filename)
        }
        let scoped = pickedURL.startAccessingSecurityScopedResource()
        defer { if scoped { pickedURL.stopAccessingSecurityScopedResource() } }
        guard let data = try? Data(contentsOf: pickedURL) else {
            throw EngineImportError.unreadable(filename)
        }
        try Self.validate(data: data, slot: slot, filename: filename)

        let destination = url(for: slot)
        let dir = destination.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let temp = dir.appendingPathComponent(".importing-\(slot.canonicalName)")
        try data.write(to: temp, options: .atomic)
        if FileManager.default.fileExists(atPath: destination.path) {
            _ = try FileManager.default.replaceItemAt(destination, withItemAt: temp)
        } else {
            try FileManager.default.moveItem(at: temp, to: destination)
        }

        let record = ImportedFile(slot: slot, originalFilename: filename,
                                  byteCount: data.count,
                                  sha256Hex: Self.sha256Hex(data),
                                  importedAt: Date())
        var files = manifest().filter { $0.slot != slot }
        files.append(record)
        saveManifest(files)
        ClassicLog.notice("Imported \(filename) into slot \(slot.rawValue) (\(data.count) bytes)")
        return record
    }

    public func remove(_ slot: EngineSlot) {
        try? FileManager.default.removeItem(at: url(for: slot))
        saveManifest(manifest().filter { $0.slot != slot })
        ClassicLog.notice("Removed imported file for slot \(slot.rawValue)")
    }

    /// The manifest record for a slot, if the file is present.
    public func record(for slot: EngineSlot) -> ImportedFile? {
        guard isPresent(slot) else { return nil }
        return manifest().first { $0.slot == slot }
    }

    /// One spoken-friendly status line per slot, for the app and diagnostics.
    public func statusLine(for slot: EngineSlot) -> String {
        guard isPresent(slot) else { return "\(slot.displayName): not imported." }
        if let r = record(for: slot) {
            let kb = max(1, r.byteCount / 1024)
            let hash = String(r.sha256Hex.prefix(12))
            return "\(slot.displayName): imported, \(kb) kilobytes, SHA-256 starts \(hash)."
        }
        return "\(slot.displayName): imported (no manifest record; re-import to record its hash)."
    }

    /// Re-hash every present file and compare with the manifest.
    /// Returns problem descriptions; empty means everything checks out.
    public func verifyManifest() -> [String] {
        var problems: [String] = []
        for slot in EngineSlot.allCases where isPresent(slot) {
            guard let r = record(for: slot) else {
                problems.append("\(slot.displayName) is present but has no manifest record.")
                continue
            }
            guard let data = try? Data(contentsOf: url(for: slot)) else {
                problems.append("\(slot.displayName) could not be read back.")
                continue
            }
            if data.count != r.byteCount {
                problems.append("\(slot.displayName) size changed since import (\(r.byteCount) to \(data.count) bytes).")
            } else if Self.sha256Hex(data) != r.sha256Hex {
                problems.append("\(slot.displayName) hash does not match its import record; re-import it.")
            }
        }
        return problems
    }

    /// Import any recognised engine files sitting in a folder (the app's
    /// Files-visible Documents folder). Files whose hash already matches
    /// the manifest are skipped, so this is safe to run on every launch.
    /// Returns spoken-friendly result lines, one per file acted on.
    @discardableResult
    public func importRecognisedFiles(fromFolder folder: URL) -> [String] {
        let fm = FileManager.default
        guard let names = try? fm.contentsOfDirectory(atPath: folder.path) else { return [] }
        var lines: [String] = []
        for name in names.sorted() {
            guard let slot = EngineSlot.slot(forFilename: name) else { continue }
            let url = folder.appendingPathComponent(name)
            if let existing = record(for: slot),
               let data = try? Data(contentsOf: url),
               Self.sha256Hex(data) == existing.sha256Hex {
                continue // already imported, unchanged
            }
            do {
                let record = try importFile(at: url)
                lines.append("\(record.originalFilename) imported from the Classic TTS folder in Files.")
            } catch {
                lines.append("\(error)")
            }
        }
        return lines
    }
}
