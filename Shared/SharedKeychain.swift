// Classic TTS: shared keychain for SETTINGS and STATUS only.
// When there is no App Group (typical Sideloadly), small settings and the
// extension's status heartbeat can still cross between app and extension
// through a shared keychain access group, if the install's signature allows
// one — the same fallback JoyBringer Voices uses. Engine files must NEVER
// go through here: they are 65–660 KB, and the keychain is a secrets store,
// not a file system (README.md section 4, option 3).
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
#if canImport(Security)
import Security
#endif

public enum SharedKeychain {
    public static let service = "nz.charlie.classictts.shared"
    static let groupSuffix = "nz.charlie.classictts.shared"

    /// Keychain groups worth trying, from a profile's entitlements and team prefixes.
    /// "TEAM.*" becomes "TEAM.nz.charlie.classictts.shared"; exact groups are kept.
    public static func candidates(keychainGroups: [String], prefixes: [String]) -> [String] {
        var out: [String] = []
        func add(_ g: String) { if !g.isEmpty && !out.contains(g) { out.append(g) } }
        for g in keychainGroups where g.hasSuffix(".*") { add(String(g.dropLast(1)) + groupSuffix) }
        for p in prefixes { add(p + "." + groupSuffix) }
        for g in keychainGroups where !g.hasSuffix("*") && g.localizedCaseInsensitiveContains("classictts") { add(g) }
        return out
    }

    #if canImport(Security)
    /// The first candidate this process is entitled to, found once per process.
    public static let group: String? = {
        let ents = AppGroup.profile?["Entitlements"] as? [String: Any]
        let kc = ents?["keychain-access-groups"] as? [String] ?? []
        var prefixes = AppGroup.profile?["ApplicationIdentifierPrefix"] as? [String] ?? []
        if let appID = ents?["application-identifier"] as? String, let dot = appID.firstIndex(of: ".") {
            prefixes.append(String(appID[..<dot]))
        }
        for g in candidates(keychainGroups: kc, prefixes: prefixes) {
            // A small write is the only reliable test: it fails with
            // errSecMissingEntitlement unless this process's signature
            // includes the group.
            var add = baseQuery(group: g, account: "probe")
            add[kSecValueData as String] = Data("ok".utf8)
            add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlock
            let status = SecItemAdd(add as CFDictionary, nil)
            if status == errSecSuccess || status == errSecDuplicateItem { return g }
        }
        return nil
    }()

    public static var isAvailable: Bool { group != nil }

    static func baseQuery(group: String, account: String) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: service,
         kSecAttrAccount as String: account,
         kSecAttrAccessGroup as String: group]
    }

    public static func read(_ account: String) -> Data? {
        guard let g = group else { return nil }
        var q = baseQuery(group: g, account: account)
        q[kSecReturnData as String] = true
        q[kSecMatchLimit as String] = kSecMatchLimitOne
        var out: CFTypeRef?
        guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess else { return nil }
        return out as? Data
    }

    @discardableResult
    public static func write(_ account: String, _ data: Data) -> Bool {
        // Guard rail: settings/status only. If this ever trips, something is
        // trying to push engine files through the keychain — don't.
        guard data.count <= 16 * 1024 else { return false }
        guard let g = group else { return false }
        let q = baseQuery(group: g, account: account)
        let attrs: [String: Any] = [kSecValueData as String: data,
                                    kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlock]
        var status = SecItemUpdate(q as CFDictionary, attrs as CFDictionary)
        if status == errSecItemNotFound {
            var add = q
            add.merge(attrs) { _, new in new }
            status = SecItemAdd(add as CFDictionary, nil)
        }
        return status == errSecSuccess
    }
    #else
    public static let group: String? = nil
    public static var isAvailable: Bool { false }
    public static func read(_ account: String) -> Data? { nil }
    @discardableResult public static func write(_ account: String, _ data: Data) -> Bool { false }
    #endif
}

/// What the extension last saw, so the app's diagnostics can show the truth
/// even when there is no App Group. Written by the extension, read by the app.
public struct ExtensionStatus: Codable {
    public var updatedAt: Date = Date()
    public var channel: String = "unknown" // "appGroup", "keychainOnly", "none"
    public var voicesListed: Int = 0
    public var softVoiceEnglishSeen: Bool = false
    public var softVoiceSpanishSeen: Bool = false
    public var smoothTalkerSeen: Bool = false
    public var appGroupID: String? = nil
    /// The extension's own bundle id and every group id it tried, so a
    /// mismatch like AltStore's team suffix is visible in diagnostics
    /// instead of guessed at.
    public var bundleID: String? = nil
    public var candidatesTried: [String]? = nil
    public var lastError: String? = nil
    public init() {}
}

public enum ExtensionStatusStore {
    private static var fileURL: URL? {
        AppGroup.current?.url.appendingPathComponent("extension-status.json")
    }

    public static func save(_ status: ExtensionStatus) {
        guard let data = try? JSONEncoder().encode(status) else { return }
        // Both channels: if the extension resolved a different group than
        // the app, the keychain copy may still get through, and vice versa.
        if let url = fileURL {
            try? data.write(to: url, options: .atomic)
        }
        SharedKeychain.write("status", data)
    }

    public static func load() -> ExtensionStatus? {
        let decoder = JSONDecoder()
        let fromFile = fileURL.flatMap { try? Data(contentsOf: $0) }
            .flatMap { try? decoder.decode(ExtensionStatus.self, from: $0) }
        let fromKeychain = SharedKeychain.read("status")
            .flatMap { try? decoder.decode(ExtensionStatus.self, from: $0) }
        switch (fromFile, fromKeychain) {
        case let (f?, k?): return f.updatedAt >= k.updatedAt ? f : k
        case let (f?, nil): return f
        case let (nil, k?): return k
        case (nil, nil): return nil
        }
    }
}
