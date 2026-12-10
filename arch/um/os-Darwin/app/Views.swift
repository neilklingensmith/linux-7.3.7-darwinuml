// SPDX-License-Identifier: GPL-2.0
//
// The window: the machines on the left, the chosen one's controls,
// settings and console on the right.

import AppKit
import SwiftUI

struct ContentView: View {
    @EnvironmentObject var library: Library

    var body: some View {
        NavigationSplitView {
            List(selection: $library.selection) {
                ForEach(library.machines) { m in
                    MachineRow(machine: m).tag(m.id)
                }
            }
            .navigationSplitViewColumnWidth(min: 180, ideal: 220)
            .toolbar {
                ToolbarItem {
                    Button { library.chooseImage() } label: {
                        Label("Add Image", systemImage: "plus")
                    }
                    .help("Add a disk image")
                }
            }
        } detail: {
            if let id = library.selection,
               let m = library.machines.first(where: { $0.id == id }) {
                MachineView(machine: m)
                    .id(m.id)
            } else {
                VStack(spacing: 12) {
                    Text("No machine").font(.title2)
                    Text("Add a Linux disk image (.img) to start it.")
                        .foregroundStyle(.secondary)
                    Button("Add Image…") { library.chooseImage() }
                }
            }
        }
        .frame(minWidth: 820, minHeight: 560)
    }
}

struct MachineRow: View {
    @ObservedObject var machine: Machine

    var body: some View {
        HStack {
            Circle()
                .fill(color)
                .frame(width: 8, height: 8)
            VStack(alignment: .leading) {
                Text(machine.name)
                Text(machine.state.rawValue)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .contextMenu {
            Button("Show in Finder") {
                NSWorkspace.shared.activateFileViewerSelecting([machine.url])
            }
            Button("Remove from List") {
                (NSApp.delegate as? AppDelegate)?.library.remove(machine)
            }
            .disabled(machine.isRunning)
        }
    }

    var color: Color {
        switch machine.state {
        case .stopped: return .gray
        case .starting, .stopping: return .orange
        case .running: return .green
        }
    }
}

struct MachineView: View {
    @ObservedObject var machine: Machine

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            header
            if let e = machine.lastError {
                Text(e)
                    .foregroundStyle(.red)
                    .textSelection(.enabled)
            }
            HStack(alignment: .top, spacing: 16) {
                SettingsForm(machine: machine)
                    .frame(width: 300)
                    .disabled(machine.isRunning)
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text("Console").font(.headline)
                        Spacer()
                        if let u = machine.logFileURL {
                            Button("Show Log File") {
                                NSWorkspace.shared.activateFileViewerSelecting([u])
                            }
                            .buttonStyle(.link)
                        }
                    }
                    LogView(text: machine.log)
                }
            }
        }
        .padding()
        .navigationTitle(machine.name)
    }

    var header: some View {
        HStack(alignment: .center) {
            VStack(alignment: .leading, spacing: 2) {
                Text(machine.name).font(.title2.bold())
                Text(machine.url.path)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                if let v = machine.vncPort, let s = machine.sshPort {
                    Text("Display: vnc://localhost:\(v)    ssh: localhost:\(s)")
                        .font(.caption.monospaced())
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                }
            }
            Spacer()
            switch machine.state {
            case .stopped:
                Button { machine.start() } label: {
                    Label("Start", systemImage: "play.fill")
                }
                .keyboardShortcut("r")
            case .starting, .running:
                Button { machine.openDisplay() } label: {
                    Label("Display", systemImage: "display")
                }
                Button { machine.openTerminal() } label: {
                    Label("Terminal", systemImage: "terminal")
                }
                Button { machine.shutDown() } label: {
                    Label("Shut Down", systemImage: "power")
                }
            case .stopping:
                ProgressView().controlSize(.small)
                Button(role: .destructive) { machine.forceStop() } label: {
                    Label("Force Stop", systemImage: "xmark.octagon")
                }
            }
        }
    }
}

struct SettingsForm: View {
    @ObservedObject var machine: Machine
    static let sizes = ["1280x800", "1440x900", "1680x1050", "1920x1080", "1920x1200",
                        "2560x1440", "2560x1600"]
    private var maxMemory: Int {
        max(1, Int(ProcessInfo.processInfo.physicalMemory >> 30) - 2)
    }

    var body: some View {
        Form {
            Section("Machine") {
                Stepper("Memory: \(machine.settings.memoryGB) GB",
                        value: $machine.settings.memoryGB, in: 1...maxMemory)
                Stepper("CPUs: \(machine.settings.cpus)",
                        value: $machine.settings.cpus, in: 1...8)
            }
            Section("Display") {
                Picker("Size", selection: size) {
                    ForEach(Self.sizes, id: \.self) { Text($0).tag($0) }
                }
                TextField("Password", text: $machine.settings.vncPassword)
                Toggle("Open when it starts", isOn: $machine.settings.openDisplay)
                Toggle("Enable 3D Acceleration", isOn: $machine.settings.accel3D)
                    .help("The guest renders with the Mac's GPU (OpenGL 4.1). Takes effect at the next start.")
            }
            Section("Shared Folder") {
                HStack {
                    Text(machine.settings.shareFolder.isEmpty
                         ? "None" : (machine.settings.shareFolder as NSString).abbreviatingWithTildeInPath)
                        .lineLimit(1)
                        .truncationMode(.middle)
                        .foregroundStyle(machine.settings.shareFolder.isEmpty ? .secondary : .primary)
                        .help(machine.settings.shareFolder)
                    Spacer()
                    Button("Choose…") { chooseShare() }
                    if !machine.settings.shareFolder.isEmpty {
                        Button("Clear") { machine.settings.shareFolder = "" }
                    }
                }
                if !machine.settings.shareFolder.isEmpty {
                    TextField("In the guest at", text: $machine.settings.shareMount)
                    TextField("Files belong to uid", text: $machine.settings.shareUID,
                              prompt: Text("the Mac's"))
                        .help("The guest user the shared files show as belonging to (1000: the first user). The Mac still decides what may be done, as your user.")
                }
            }
            Section("Access") {
                TextField("ssh user", text: $machine.settings.sshUser,
                          prompt: Text("your Mac user name"))
                TextField("More ports", text: $machine.settings.forwards,
                          prompt: Text("8080:80 …"))
                    .help("HOSTPORT:GUESTPORT pairs forwarded from localhost; ssh (22) always is")
                TextField("Kernel arguments", text: $machine.settings.extraArgs,
                          prompt: Text("none"))
            }
        }
        .formStyle(.grouped)
    }

    private func chooseShare() {
        let panel = NSOpenPanel()
        panel.title = "Share a folder with \(machine.name)"
        panel.message = "The guest sees it, and can change it, while it runs."
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = true
        panel.prompt = "Share"
        if panel.runModal() == .OK, let u = panel.url {
            machine.settings.shareFolder = u.path
        }
    }

    private var size: Binding<String> {
        Binding(
            get: { "\(machine.settings.width)x\(machine.settings.height)" },
            set: { s in
                let p = s.split(separator: "x").compactMap { Int($0) }
                if p.count == 2 {
                    machine.settings.width = p[0]
                    machine.settings.height = p[1]
                }
            })
    }
}

/// a console: a read-only text view that follows the end
struct LogView: NSViewRepresentable {
    var text: String

    func makeNSView(context: Context) -> NSScrollView {
        let scroll = NSTextView.scrollableTextView()
        let tv = scroll.documentView as! NSTextView
        tv.isEditable = false
        tv.isRichText = false
        tv.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        tv.textContainerInset = NSSize(width: 4, height: 4)
        scroll.borderType = .bezelBorder
        return scroll
    }

    func updateNSView(_ scroll: NSScrollView, context: Context) {
        let tv = scroll.documentView as! NSTextView
        guard tv.string != text else { return }
        let atEnd = scroll.verticalScroller.map { $0.floatValue > 0.98 } ?? true ||
            scroll.documentVisibleRect.maxY >= tv.bounds.maxY - 20
        if text.hasPrefix(tv.string) && !tv.string.isEmpty {
            tv.textStorage?.append(NSAttributedString(
                string: String(text.dropFirst(tv.string.count)),
                attributes: [.font: tv.font!, .foregroundColor: NSColor.textColor]))
        } else {
            tv.string = text
        }
        if atEnd { tv.scrollToEndOfDocument(nil) }
    }
}
