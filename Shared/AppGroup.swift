// Classic TTS: finding the App Group the app and the voice extension share.
// Sideloading tools re-sign the app with your own Apple ID and rename the
// App Group by appending your team id (AltStore: the app resolved
// group.nz.charlie.classictts.<TEAMID> on Charlie's iPhone). The catch that
// bit us: the extension cannot rely on its own bundle for the granted name.
// An .appex has no embedded.mobileprovision of its own, and AltStore's
// ALTAppGroups record may only be written into the host app's Info.plist,
// so the extension resolved no group at all, fell back to private storage,
// saw no imported engine files, and listed only the placeholder voice.
// So resolution now looks everywhere either side can see:
//   1. ALTAppGroups / ClassicTTSAppGroups in this bundle's Info.plist and,
//      for the extension, the host app's Info.plist (../../ from the appex).
//   2. App Groups in this bundle's provisioning profile and the host app's.
//   3. Names derived from the bundle id, understanding AltStore's suffixes:
//      app nz.charlie.classictts.<TEAMID> and extension
//      nz.charlie.classictts.voices.<TEAMID> both derive
//      group.nz.charlie.classictts.<TEAMID>.
//   4. The built-in unsigned name, last.
// Both sides run the same code over the same inputs, so they agree. If no
// group resolves (typical Sideloadly), EngineFileStore falls back to
// private storage and the app explains that VoiceOver cannot see the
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

    /// Bundles to inspect for signing records: this process's bundle, plus
    /// the host app bundle when running as an extension
    /// (…/ClassicTTS.app/PlugIns/ClassicTTSExtension.appex → …/ClassicTTS.app).
    /// The host app is where the provisioning profile and AltStore's
    /// ALTAppGroups record reliably live.
    public static var bundlesToInspect: [Bundle] {
        var bundles = [Bundle.main]
        let url = Bundle.main.bundleURL
        if url.pathExtension == "appex" {
            let hostURL = url.deletingLastPathComponent().deletingLastPathComponent()
            if hostURL.pathExtension == "app", let host = Bundle(url: hostURL) {
                bundles.append(host)
            }
        }
        return bundles
    }

    /// The first provisioning profile found in this bundle or the host app's.
    public static let profile: [String: Any]? = {
        for bundle in bundlesToInspect {
            if let url = bundle.url(forResource: "embedded", withExtension: "mobileprovision"),
               let data = try? Data(contentsOf: url),
               let plist = profilePlist(data) {
                return plist
            }
        }
        return nil
    }()

    /// Group ids derived from a bundle id, understanding sideload suffixes.
    /// Pure; host-tested.
    ///   nz.charlie.classictts                 → group.nz.charlie.classictts
    ///   nz.charlie.classictts.<TEAMID>        → group.nz.charlie.classictts.<TEAMID>
    ///   nz.charlie.classictts.voices          → group.nz.charlie.classictts
    ///   nz.charlie.classictts.voices.<TEAMID> → group.nz.charlie.classictts.<TEAMID>
    public static func derivedGroups(bundleID: String?) -> [String] {
        guard let id = bundleID, !id.isEmpty else { return [] }
        var out: [String] = []
        func add(_ g: String) { if !out.contains(g) { out.append(g) } }
        if let range = id.range(of: ".voices.") {
            // Extension id with a team suffix after ".voices".
            let app = String(id[..<range.lowerBound])
            let team = String(id[range.upperBound...])
            if !team.isEmpty { add("group." + app + "." + team) }
            add("group." + app)
        } else if id.hasSuffix(".voices") {
            add("group." + String(id.dropLast(".voices".count)))
        } else {
            // The app itself, possibly with a team suffix already attached:
            // group.<bundle id> is exactly AltStore's granted name.
            add("group." + id)
        }
        return out
    }

    /// Candidate group ids, best first: groups recorded by sideloading tools,
    /// groups from provisioning profiles, names derived from the bundle id,
    /// then the built-in unsigned name. Sorting inside each source keeps the
    /// app and the extension in agreement.
    public static func candidates(profileGroups: [String], infoPlistGroups: [String], bundleID: String?) -> [String] {
        var out: [String] = []
        func add(_ list: [String]) {
            for g in list where !g.isEmpty && !out.contains(g) { out.append(g) }
        }
        let ours = { (g: String) in g.localizedCaseInsensitiveContains("classictts") }
        add(infoPlistGroups.filter(ours).sorted())
        add(profileGroups.filter(ours).sorted())
        add(derivedGroups(bundleID: bundleID))
        add(infoPlistGroups.filter { !ours($0) }.sorted())
        add(profileGroups.filter { !ours($0) }.sorted())
        add([builtInName])
        return out
    }

    /// Every candidate this process will try, gathered from this bundle and
    /// (for the extension) the host app bundle. Kept for diagnostics.
    public static func gatheredCandidates() -> [String] {
        var profileGroups: [String] = []
        var plistGroups: [String] = []
        for bundle in bundlesToInspect {
            if let url = bundle.url(forResource: "embedded", withExtension: "mobileprovision"),
               let data = try? Data(contentsOf: url) {
                profileGroups += groups(inProfile: data)
            }
            for key in ["ALTAppGroups", "ClassicTTSAppGroups"] {
                if let list = bundle.object(forInfoDictionaryKey: key) as? [String] {
                    plistGroups += list
                }
            }
        }
        return candidates(profileGroups: profileGroups, infoPlistGroups: plistGroups,
                          bundleID: Bundle.main.bundleIdentifier)
    }

    /// The first candidate the system will give us a container for.
    /// On iOS containerURL is nil for a group this process is not entitled
    /// to, so the first hit is a group we genuinely belong to.
    public static func resolve() -> (id: String, url: URL)? {
        #if os(Linux)
        return nil
        #else
        let fm = FileManager.default
        for id in gatheredCandidates() {
            if let url = fm.containerURL(forSecurityApplicationGroupIdentifier: id) { return (id, url) }
        }
        return nil
        #endif
    }

    /// Resolved once per process.
    public static let current: (id: String, url: URL)? = resolve()
}
