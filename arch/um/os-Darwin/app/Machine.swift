// SPDX-License-Identifier: GPL-2.0
//
// A machine: a disk image, its settings, and while it runs, the UML
// process (Contents/Helpers/linux) and its network (Contents/Helpers/gvproxy),
// started as build-darwin/scripts/run-gnome.sh starts them.

import AppKit
import Darwin
import Foundation

struct MachineSettings: Codable, Equatable {
    var memoryGB = 4
    var cpus = 4
    var width = 1280
    var height = 800
    var vncPassword = "uml"
    var sshUser = ""
    /// more forwards, "HOSTPORT:GUESTPORT ..."; guest port 22 always gets one
    var forwards = ""
    /// more arguments for the kernel's command line
    var extraArgs = ""
    var openDisplay = true
    /// 3D on the Mac's GPU (virtio_gpu_um.virgl=1); off by default, as it
    /// has shown flicker on some Macs
    var accel3D = false
    /// a Mac directory shared with the guest (hostfs), "" for none
    var shareFolder = ""
    /// where the guest mounts it
    var shareMount = "/mnt/host"
    /// the guest user its files show as belonging to ("" the Mac's numbers)
    var shareUID = "1000"

    init() {}

    /// settings saved by an older version lack the newer keys: defaults
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let d = MachineSettings()
        memoryGB = try c.decodeIfPresent(Int.self, forKey: .memoryGB) ?? d.memoryGB
        cpus = try c.decodeIfPresent(Int.self, forKey: .cpus) ?? d.cpus
        width = try c.decodeIfPresent(Int.self, forKey: .width) ?? d.width
        height = try c.decodeIfPresent(Int.self, forKey: .height) ?? d.height
        vncPassword = try c.decodeIfPresent(String.self, forKey: .vncPassword) ?? d.vncPassword
        sshUser = try c.decodeIfPresent(String.self, forKey: .sshUser) ?? d.sshUser
        forwards = try c.decodeIfPresent(String.self, forKey: .forwards) ?? d.forwards
        extraArgs = try c.decodeIfPresent(String.self, forKey: .extraArgs) ?? d.extraArgs
        openDisplay = try c.decodeIfPresent(Bool.self, forKey: .openDisplay) ?? d.openDisplay
        accel3D = try c.decodeIfPresent(Bool.self, forKey: .accel3D) ?? d.accel3D
        shareFolder = try c.decodeIfPresent(String.self, forKey: .shareFolder) ?? d.shareFolder
        shareMount = try c.decodeIfPresent(String.self, forKey: .shareMount) ?? d.shareMount
        shareUID = try c.decodeIfPresent(String.self, forKey: .shareUID) ?? d.shareUID
    }
}

@MainActor
final class Machine: ObservableObject, Identifiable {
    enum State: String {
        case stopped = "Stopped", starting = "Starting", running = "Running",
             stopping = "Shutting down"
    }

    let url: URL
    nonisolated var id: String { url.path }
    var name: String { url.deletingPathExtension().lastPathComponent }

    @Published var settings: MachineSettings {
        didSet { if settings != oldValue { onChange?() } }
    }
    @Published private(set) var state = State.stopped
    @Published private(set) var log = ""
    @Published private(set) var vncPort: Int?
    @Published private(set) var sshPort: Int?
    @Published var lastError: String?
    @Published private(set) var logFileURL: URL?

    var onChange: (() -> Void)?
    /// ports other machines hold
    var portsInUse: () -> Set<Int> = { [] }

    private var linux: Process?
    private var gvproxy: Process?
    private var netDir: String?
    private var logFile: FileHandle?
    /// open the display when the guest first switches it on
    private var displayPending = false

    static let maxLog = 300_000
    static let macAddress = "5a:94:ef:e4:0c:ee"

    init(url: URL, settings: MachineSettings = MachineSettings()) {
        self.url = url
        self.settings = settings
    }

    var isRunning: Bool { state != .stopped }

    // MARK: - helpers in the bundle

    static func helper(_ name: String) -> URL {
        Bundle.main.bundleURL.appendingPathComponent("Contents/Helpers/\(name)")
    }

    // MARK: - starting

    func start() {
        guard state == .stopped else { return }
        lastError = nil
        state = .starting
        Task { await startTask() }
    }

    private func fail(_ message: String) {
        lastError = message
        append("UML.app: \(message)\n")
        cleanUp()
        state = .stopped
    }

    private func startTask() async {
        let fm = FileManager.default
        guard fm.isWritableFile(atPath: url.path) else {
            return fail("cannot write \(url.path)")
        }
        // another UML on the image would corrupt it
        if let pids = run("/usr/sbin/lsof", ["-t", "--", url.path]),
           !pids.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return fail("the image is in use by process \(pids.split(separator: "\n").joined(separator: " ")): another UML on it?")
        }

        // ports
        var taken = portsInUse()
        guard let vnc = Self.freePort(from: 5901, avoiding: taken) else {
            return fail("no free port for the display")
        }
        taken.insert(vnc)
        guard let ssh = Self.freePort(from: 2222, avoiding: taken) else {
            return fail("no free port for ssh")
        }
        taken.insert(ssh)
        var forwards = [(ssh, 22)]
        for f in settings.forwards.split(whereSeparator: { $0 == " " || $0 == "," }) {
            let p = f.split(separator: ":")
            guard p.count == 2, let h = Int(p[0]), let g = Int(p[1]),
                  (1...65535).contains(h), (1...65535).contains(g) else {
                return fail("\"\(f)\" is not HOSTPORT:GUESTPORT")
            }
            guard !taken.contains(h), Self.portIsFree(h) else {
                return fail("port \(h) of localhost is in use")
            }
            taken.insert(h)
            forwards.append((h, g))
        }
        if settings.vncPassword.contains(",") {
            return fail("the display's password may not contain a comma")
        }
        var isDir: ObjCBool = false
        let share = settings.shareFolder
        if !share.isEmpty {
            guard fm.fileExists(atPath: share, isDirectory: &isDir), isDir.boolValue else {
                return fail("the shared folder \(share) is not there")
            }
            guard settings.shareMount.range(of: "^/[A-Za-z0-9._/-]*$", options: .regularExpression) != nil else {
                return fail("the guest's mount point must be a path of letters, digits and ._/-")
            }
            guard settings.shareUID.allSatisfy(\.isNumber) else {
                return fail("the shared files' owner must be a number (a guest uid) or empty")
            }
        }

        // the log
        let logs = fm.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Logs/UML", isDirectory: true)
        try? fm.createDirectory(at: logs, withIntermediateDirectories: true)
        let stamp = Self.stampFormatter.string(from: Date())
        let logURL = logs.appendingPathComponent("\(name)-\(stamp).log")
        fm.createFile(atPath: logURL.path, contents: nil)
        logFile = try? FileHandle(forWritingTo: logURL)
        logFileURL = logURL
        log = ""

        // the network: gvproxy, on sockets in a directory of its own (short:
        // a socket's path has at most 104 bytes)
        var template = Array("/tmp/uml-app.XXXXXX".utf8CString)
        guard let dirp = mkdtemp(&template) else { return fail("mkdtemp failed") }
        let dir = String(cString: dirp)
        netDir = dir
        let gv = Process()
        gv.executableURL = Self.helper("gvproxy")
        gv.arguments = ["-listen-vfkit", "unixgram://\(dir)/net.sock",
                        "-listen", "unix://\(dir)/api.sock",
                        "-ssh-port", "-1", "-log-file", "\(dir)/gvproxy.log"]
        gv.standardInput = FileHandle.nullDevice
        gv.standardOutput = FileHandle.nullDevice
        gv.standardError = FileHandle.nullDevice
        do { try gv.run() } catch { return fail("cannot start gvproxy: \(error.localizedDescription)") }
        gvproxy = gv
        var ready = false
        for _ in 0..<50 {
            if fm.fileExists(atPath: "\(dir)/net.sock") && fm.fileExists(atPath: "\(dir)/api.sock") {
                ready = true
                break
            }
            if !gv.isRunning { break }
            try? await Task.sleep(nanoseconds: 100_000_000)
        }
        guard ready else {
            let tail = (try? String(contentsOfFile: "\(dir)/gvproxy.log", encoding: .utf8)) ?? ""
            return fail("gvproxy did not start: \(tail.suffix(300))")
        }
        for (h, g) in forwards {
            let body = "{\"local\":\"127.0.0.1:\(h)\",\"remote\":\"192.168.127.2:\(g)\"}"
            guard run("/usr/bin/curl", ["-sSf", "--unix-socket", "\(dir)/api.sock", "-X", "POST",
                                        "-d", body, "http://gvproxy/services/forwarder/expose"]) != nil else {
                return fail("cannot forward port \(h) to the guest's \(g)")
            }
            append("UML.app: forwarding 127.0.0.1:\(h) -> guest port \(g)\n")
        }

        // UML
        var args = ["mem=\(settings.memoryGB)G", "ncpus=\(settings.cpus)",
                    "ubd0=\(url.path)", "root=/dev/ubda",
                    "vnc=\(vnc),\(settings.width)x\(settings.height),password=\(settings.vncPassword)"]
        // the shared folder: through a link here, so that its name
        // (spaces, commas) never reaches the kernel's command line; the
        // guest's systemd mounts it
        if !share.isEmpty {
            do {
                try fm.createSymbolicLink(atPath: "\(dir)/share", withDestinationPath: share)
            } catch {
                return fail("cannot share \(share): \(error.localizedDescription)")
            }
            var opts = "nofail"
            if !settings.shareUID.isEmpty {
                opts += ",uid=\(settings.shareUID),gid=\(settings.shareUID)"
            }
            args += ["hostfs=\(dir)/share",
                     "systemd.mount-extra=none:\(settings.shareMount):hostfs:\(opts)"]
            append("UML.app: sharing \(share) at the guest's \(settings.shareMount)\n")
        }
        if settings.accel3D {
            args.append("virtio_gpu_um.virgl=1")
        }
        args += settings.extraArgs.split(separator: " ").map(String.init)
        args.append("vec0:transport=unixgram,dst=\(dir)/net.sock,mac=\(Self.macAddress)")
        let uml = Process()
        uml.executableURL = Self.helper("linux")
        uml.arguments = args
        uml.currentDirectoryURL = URL(fileURLWithPath: dir)
        uml.standardInput = FileHandle.nullDevice
        let pipe = Pipe()
        uml.standardOutput = pipe
        uml.standardError = pipe
        pipe.fileHandleForReading.readabilityHandler = { [weak self] h in
            let data = h.availableData
            guard !data.isEmpty else {
                h.readabilityHandler = nil
                return
            }
            let text = String(decoding: data, as: UTF8.self)
            DispatchQueue.main.async { self?.append(text, raw: data) }
        }
        uml.terminationHandler = { [weak self] p in
            let status = p.terminationStatus, reason = p.terminationReason
            DispatchQueue.main.async { self?.ended(status: status, reason: reason) }
        }
        append("UML.app: \(Self.helper("linux").path) \(args.joined(separator: " "))\n"
            .replacingOccurrences(of: "password=\(settings.vncPassword)", with: "password=(set)"))
        do { try uml.run() } catch { return fail("cannot start linux: \(error.localizedDescription)") }
        linux = uml
        vncPort = vnc
        sshPort = ssh
        state = .running

        // the display, once the guest shows something on it: the VNC
        // server says "vnc: display on" when its compositor first sets a
        // mode (a viewer that connects earlier, to a server with nothing on
        // its screen, can fail); failing that, after 3 minutes if it listens
        if settings.openDisplay {
            displayPending = true
            try? await Task.sleep(nanoseconds: 180_000_000_000)
            if displayPending && state == .running && Self.canConnect(vnc) {
                displayPending = false
                openDisplay()
            }
        }
    }

    // MARK: - stopping

    /// a press of the power button: the guest shuts down in order
    func shutDown() {
        guard let uml = linux, state == .running || state == .starting else { return }
        state = .stopping
        append("UML.app: asking the guest to power off\n")
        kill(uml.processIdentifier, SIGTERM)
    }

    /// the process (and its guest processes) ends at once
    func forceStop() {
        guard let uml = linux, uml.isRunning else { return }
        append("UML.app: forcing it off\n")
        let pid = uml.processIdentifier
        kill(-pid, SIGKILL)	// its process group: it and its stubs
        kill(pid, SIGKILL)
    }

    private func ended(status: Int32, reason: Process.TerminationReason) {
        let how = reason == .uncaughtSignal ? "killed by signal \(status)" : "exit status \(status)"
        append("UML.app: linux ended: \(how)\n")
        if reason == .uncaughtSignal && status != SIGKILL {
            lastError = "UML ended with signal \(status)"
        }
        cleanUp()
        state = .stopped
    }

    private func cleanUp() {
        displayPending = false
        if let gv = gvproxy, gv.isRunning { gv.terminate() }
        gvproxy = nil
        linux = nil
        if let d = netDir { try? FileManager.default.removeItem(atPath: d) }
        netDir = nil
        vncPort = nil
        sshPort = nil
        try? logFile?.close()
        logFile = nil
    }

    // MARK: - display and terminal

    func openDisplay() {
        guard let port = vncPort else { return }
        let pass = settings.vncPassword.addingPercentEncoding(withAllowedCharacters: .urlPasswordAllowed) ?? ""
        if let u = URL(string: "vnc://:\(pass)@localhost:\(port)") {
            NSWorkspace.shared.open(u)
        }
    }

    func openTerminal() {
        guard let port = sshPort else { return }
        let user = settings.sshUser.isEmpty ? "" : "\(settings.sshUser)@"
        let alias = "uml-" + name.filter { $0.isLetter || $0.isNumber || $0 == "-" }
        let script = """
            #!/bin/sh
            exec ssh -p \(port) -o HostKeyAlias=\(alias) -o StrictHostKeyChecking=accept-new \(user)localhost

            """
        let f = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("uml-\(alias).command")
        do {
            try script.write(to: f, atomically: true, encoding: .utf8)
            chmod(f.path, 0o755)
            let terminal = URL(fileURLWithPath: "/System/Applications/Utilities/Terminal.app")
            NSWorkspace.shared.open([f], withApplicationAt: terminal,
                                    configuration: NSWorkspace.OpenConfiguration())
        } catch {
            lastError = "cannot open a terminal: \(error.localizedDescription)"
        }
    }

    // MARK: - the console

    private func append(_ text: String, raw: Data? = nil) {
        try? logFile?.write(contentsOf: raw ?? Data(text.utf8))
        log += Self.clean(text)
        // (the line may come in two reads: look at the console's end)
        if displayPending && state == .running && log.suffix(200 + text.count).contains("vnc: display on") {
            displayPending = false
            openDisplay()
        }
        if log.count > Self.maxLog {
            log = String(log.suffix(Self.maxLog * 3 / 4))
        }
    }

    /// without terminal escapes and carriage returns
    static func clean(_ s: String) -> String {
        var out = ""
        var it = s.unicodeScalars.makeIterator()
        while let c = it.next() {
            if c == "\u{1b}" {
                // CSI: ESC [ ... final byte in @..~
                if let n = it.next(), n == "[" {
                    while let k = it.next(), !(0x40...0x7e).contains(k.value) {}
                }
                continue
            }
            if c == "\r" { continue }
            out.unicodeScalars.append(c)
        }
        return out
    }

    // MARK: - utilities

    static let stampFormatter: DateFormatter = {
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd-HHmmss"
        return f
    }()

    /// run a tool, its output, or nil if it failed
    @discardableResult
    func run(_ tool: String, _ args: [String]) -> String? {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: tool)
        p.arguments = args
        let out = Pipe()
        p.standardOutput = out
        p.standardError = FileHandle.nullDevice
        do { try p.run() } catch { return nil }
        let data = out.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        let s = String(decoding: data, as: UTF8.self)
        // lsof exits 1 when nothing has the file open
        if tool.hasSuffix("lsof") { return s }
        return p.terminationStatus == 0 ? s : nil
    }

    static func portIsFree(_ port: Int) -> Bool {
        let fd = socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        var addr = sockaddr_in()
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = in_port_t(UInt16(port).bigEndian)
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")
        let r = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        return r == 0
    }

    static func freePort(from: Int, avoiding: Set<Int>) -> Int? {
        (from..<(from + 100)).first { !avoiding.contains($0) && portIsFree($0) }
    }

    static func canConnect(_ port: Int) -> Bool {
        let fd = socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        var addr = sockaddr_in()
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = in_port_t(UInt16(port).bigEndian)
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")
        return withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0
            }
        }
    }
}
