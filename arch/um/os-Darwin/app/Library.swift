// SPDX-License-Identifier: GPL-2.0
//
// The machines the app knows: disk images the user opened, with their
// settings, kept in the app's preferences.

import AppKit
import Foundation
import UniformTypeIdentifiers

@MainActor
final class Library: ObservableObject {
    @Published private(set) var machines: [Machine] = []
    @Published var selection: String?

    private struct Saved: Codable {
        var path: String
        var settings: MachineSettings
    }
    private static let key = "machines"

    init() {
        if let data = UserDefaults.standard.data(forKey: Self.key),
           let saved = try? JSONDecoder().decode([Saved].self, from: data) {
            var seen = Set<String>()
            for s in saved {
                // the first of entries for the same file wins
                let real = URL(fileURLWithPath: s.path).resolvingSymlinksInPath().path
                guard seen.insert(real).inserted else { continue }
                adopt(Machine(url: URL(fileURLWithPath: s.path), settings: s.settings))
            }
        }
        selection = machines.first?.id
    }

    private func adopt(_ m: Machine) {
        m.onChange = { [weak self] in self?.save() }
        m.portsInUse = { [weak self, weak m] in
            var s = Set<Int>()
            for o in self?.machines ?? [] where o !== m {
                if let p = o.vncPort { s.insert(p) }
                if let p = o.sshPort { s.insert(p) }
            }
            return s
        }
        machines.append(m)
    }

    func save() {
        let saved = machines.map { Saved(path: $0.url.path, settings: $0.settings) }
        if let data = try? JSONEncoder().encode(saved) {
            UserDefaults.standard.set(data, forKey: Self.key)
        }
    }

    @discardableResult
    func add(_ url: URL) -> Machine {
        // one machine per image file, whatever path reaches it
        // (/tmp and /private/tmp, links): compare the real paths
        let url = url.standardizedFileURL
        let real = url.resolvingSymlinksInPath().path
        if let m = machines.first(where: { $0.url.resolvingSymlinksInPath().path == real }) {
            selection = m.id
            return m
        }
        let m = Machine(url: url)
        adopt(m)
        save()
        selection = m.id
        return m
    }

    func remove(_ m: Machine) {
        guard !m.isRunning else { return }
        machines.removeAll { $0 === m }
        if selection == m.id { selection = machines.first?.id }
        save()
    }

    var running: [Machine] { machines.filter { $0.isRunning } }

    func chooseImage() {
        let panel = NSOpenPanel()
        panel.title = "Choose a UML disk image"
        panel.message = "A raw ext4 disk image with a Linux system for UML"
        panel.allowsMultipleSelection = true
        panel.canChooseDirectories = false
        if panel.runModal() == .OK {
            for u in panel.urls { add(u) }
        }
    }
}
