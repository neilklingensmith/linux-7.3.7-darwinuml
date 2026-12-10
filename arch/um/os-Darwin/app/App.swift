// SPDX-License-Identifier: GPL-2.0
//
// UML.app: runs User Mode Linux machines from disk images.  The kernel
// (Contents/Helpers/linux, with vmlinux inside) and its network
// (Contents/Helpers/gvproxy) are in the bundle; images are separate files,
// chosen in the window or opened from the Finder.

import AppKit
import SwiftUI

@main
struct UMLApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var delegate

    var body: some Scene {
        Window(Bundle.main.object(forInfoDictionaryKey: "CFBundleName") as? String ?? "UML", id: "main") {
            ContentView()
                .environmentObject(delegate.library)
        }
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("Add Image…") { delegate.library.chooseImage() }
                    .keyboardShortcut("o")
            }
        }
    }
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    let library = Library()
    private var quitWatch: Timer?

    /// UML_AUTOSTART=IMAGE starts that image at launch (for scripts and
    /// tests; UML_AUTOSTART_NODISPLAY=1 leaves the display closed)
    func applicationDidFinishLaunching(_ notification: Notification) {
        let env = ProcessInfo.processInfo.environment
        if let path = env["UML_AUTOSTART"] {
            let m = library.add(URL(fileURLWithPath: path))
            if env["UML_AUTOSTART_NODISPLAY"] == "1" { m.settings.openDisplay = false }
            m.start()
        }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        for u in urls { library.add(u) }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        library.running.isEmpty
    }

    /// running machines are shut down first (their disks would be left
    /// mid-write otherwise), and forced off if they take too long
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        let running = library.running
        guard !running.isEmpty else { return .terminateNow }
        let alert = NSAlert()
        alert.messageText = running.count == 1
            ? "\(running[0].name) is running."
            : "\(running.count) machines are running."
        alert.informativeText = "Quitting shuts them down first."
        alert.addButton(withTitle: "Shut Down and Quit")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return .terminateCancel }
        for m in running { m.shutDown() }
        let deadline = Date().addingTimeInterval(120)
        quitWatch = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] t in
            MainActor.assumeIsolated {
                guard let self else { return }
                let left = self.library.running
                if left.isEmpty {
                    t.invalidate()
                    NSApp.reply(toApplicationShouldTerminate: true)
                } else if Date() > deadline {
                    for m in left { m.forceStop() }
                }
            }
        }
        return .terminateLater
    }
}
