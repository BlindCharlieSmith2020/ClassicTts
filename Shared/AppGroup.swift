// Classic TTS: finding the App Group the app and the voice extension share.
// Mirrors JoyBringer Voices' AppGroup resolver: sideloading tools re-sign the
// app with your own Apple ID and may rename the App Group, so we look at the
// groups this install was really signed with, and both sides pick the same
// one. If no group resolves (typical Sideloadly), EngineFileStore falls back
// to private storage and the app explains that VoiceOver cannot see the
// imported files — see README.md section 4.
// Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum AppGroup {
    /// The group name used by the unsigned IPA.
    public static let builtInName = "group.nz.charlie.classictts"

    /// The property list inside a provisioning profile file (embedded.mobileprovision),
    /// which is a signed blob with plain XML in the middle.
    public static func profilePlist(_ data: Data) -> [String: Any]? {
        let start = Data("<?xml".utf8), end = Data("</plist>".utf8)
        guard let s = data.range(of: start), let e = data.range(of: end, in: s.lowerBound..<data.endIndex) else { return nil }
        let xml = data.subdata(in: s.lowerBound..<e.upperBound)
        return try? PropertyListSerialization.propertyList(from: xml, options: [], format: nil) as? [String: Any]
    }

    /// App Group ids found in a provisioning profile file.
    public static func groups(inProfile data: Data) -> [String] {
        guard let ents = profilePlist(data)?["Entitlements"] as? [String: Any],
              let groups = ents["com.apple.security.application-groups"] as? [String] else { return [] }
        return groups
    }

    /// This bundle's own provisioning profile, if it was signed with one.
    public static let profile: [String: Any]? = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision")
        .flatMap { try? Data(contentsOf: $0) }.flatMap(profilePlist)

    /// Candidate group ids, best first: the built-in name, groups from this bundle's profile,
    /// groups listed in Info.plist by sideloading tools, then names derived from the bundle id.
    /// Sorting inside each source keeps the app and the extension in agreement.
    public static func candidates(profileGroups: [String], infoPlistGroups: [String], bundleID: String?) -> [String] {
        var out: [String] = [builtInName]
        func add(_ list: [String]) {
            for g in list where !out.contains(g) { out.append(g) }
        }
        let ours = { (g: String) in g.localizedCaseInsensitiveContains("classictts") }
        add(profileGroups.filter(ours).sorted())
        add(infoPlistGroups.filter(ours).sorted())
        add(profileGroups.filter { !ours($0) }.sorted())
        if let id = bundleID {
            // The extension's id is the app's id plus ".voices".
            let app = id.hasSuffix(".voices") ? String(id.dropLast(".voices".count)) : id
            add(["group." + app])
        }
        return out
    }

    /// The first candidate the system will give us a container for.
    public static func resolve() -> (id: String, url: URL)? {
        #if os(Linux)
        return nil
        #else
        let fm = FileManager.default
        let profile = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision")
            .flatMap { try? Data(contentsOf: $0) }.map(groups(inProfile:)) ?? []
        var plistGroups: [String] = []
        for key in ["ALTAppGroups", "ClassicTTSAppGroups"] {
            if let list = Bundle.main.object(forInfoDictionaryKey: key) as? [String] { plistGroups += list }
        }
        for id in candidates(profileGroups: profile, infoPlistGroups: plistGroups, bundleID: Bundle.main.bundleIdentifier) {
            if let url = fm.containerURL(forSecurityApplicationGroupIdentifier: id) { return (id, url) }
        }
        return nil
        #endif
    }

    /// Resolved once per process.
    public static let current: (id: String, url: URL)? = resolve()
}
