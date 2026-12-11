import Foundation
import Darwin

/// Where the app keeps things. Nothing is ever written inside the app bundle.
struct AppPaths {
    let support: URL      // ASTRALA_DATA for the server
    let logs: URL
    let testMode: Bool
    let resources: URL

    static func current() -> AppPaths {
        let env = ProcessInfo.processInfo.environment
        let fm = FileManager.default
        let home = fm.homeDirectoryForCurrentUser
        let support: URL
        let logs: URL
        if let o = env["ASTRALA_APP_SUPPORT"], !o.isEmpty {   // tests: never touch the real folders
            support = URL(fileURLWithPath: o, isDirectory: true)
            logs = support.appendingPathComponent("Logs", isDirectory: true)
        } else {
            support = home.appendingPathComponent("Library/Application Support/Astrala", isDirectory: true)
            logs = home.appendingPathComponent("Library/Logs/Astrala", isDirectory: true)
        }
        for d in [support, logs] {
            try? fm.createDirectory(at: d, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        }
        return AppPaths(support: support, logs: logs, testMode: env["ASTRALA_APP_TEST"] == "1",
                        resources: Bundle.main.resourceURL ?? URL(fileURLWithPath: "/nonexistent"))
    }

    var codeDir: URL { resources.appendingPathComponent("app", isDirectory: true) }
    var serverLog: URL { logs.appendingPathComponent("server.log") }
    var appLog: URL { logs.appendingPathComponent("app.log") }
    var stateFile: URL { support.appendingPathComponent("app-state.json") }
    var lockFile: URL { support.appendingPathComponent(".astrala-app.lock") }
    var buildInfo: URL { resources.appendingPathComponent("build-info.json") }
}

/// Preferences: UserDefaults normally; a plist in the test folder when ASTRALA_APP_SUPPORT is set.
final class Prefs {
    private let file: URL?
    private var dict: [String: Any] = [:]
    private let defaults = UserDefaults.standard
    static let defaultPort = 8080

    init(paths: AppPaths) {
        if ProcessInfo.processInfo.environment["ASTRALA_APP_SUPPORT"] != nil {
            file = paths.support.appendingPathComponent("app-preferences.plist")
            if let data = try? Data(contentsOf: file!),
               let d = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any] { dict = d }
        } else {
            file = nil
        }
    }

    private func get(_ k: String) -> Any? { file != nil ? dict[k] : defaults.object(forKey: k) }
    private func set(_ k: String, _ v: Any) {
        if let file {
            dict[k] = v
            if let data = try? PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0) {
                try? data.write(to: file, options: .atomic)
            }
        } else {
            defaults.set(v, forKey: k)
        }
    }

    var port: Int {
        get {
            if let e = ProcessInfo.processInfo.environment["ASTRALA_APP_PORT"], let p = Prefs.validPort(e) { return p }
            return (get("port") as? Int).flatMap { Prefs.validPort(String($0)) } ?? Prefs.defaultPort
        }
        set { set("port", newValue) }
    }
    var startOnOpen: Bool { get { get("startOnOpen") as? Bool ?? true } set { set("startOnOpen", newValue) } }
    var loadModelAtStart: Bool { get { get("loadModelAtStart") as? Bool ?? true } set { set("loadModelAtStart", newValue) } }
    var openBrowserWhenReady: Bool { get { get("openBrowserWhenReady") as? Bool ?? true } set { set("openBrowserWhenReady", newValue) } }
    var keepAwake: Bool { get { get("keepAwake") as? Bool ?? true } set { set("keepAwake", newValue) } }
    var askedAboutLogin: Bool { get { get("askedAboutLogin") as? Bool ?? false } set { set("askedAboutLogin", newValue) } }

    static func validPort(_ s: String) -> Int? {
        let t = s.trimmingCharacters(in: .whitespaces)
        guard !t.isEmpty, t.count <= 5, t.allSatisfy({ $0.isASCII && $0.isNumber }), let p = Int(t), (1024...65535).contains(p) else { return nil }
        return p
    }
}

/// Appends to a log file and rotates it by size (name.log → name.1.log … name.3.log).
final class LogWriter {
    private let url: URL
    private let maxBytes: UInt64
    private let keep: Int
    private let queue = DispatchQueue(label: "astrala.log")
    private var handle: FileHandle?
    private var written: UInt64 = 0

    init(url: URL, maxBytes: UInt64 = 5 * 1024 * 1024, keep: Int = 3) {
        self.url = url; self.maxBytes = maxBytes; self.keep = keep
    }

    private func open() {
        // O_APPEND: another process (a second app instance about to exit) may append to the same file
        let fd = Darwin.open(url.path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0o600)
        handle = fd >= 0 ? FileHandle(fileDescriptor: fd, closeOnDealloc: true) : nil
        written = (try? FileManager.default.attributesOfItem(atPath: url.path)[.size] as? UInt64) ?? 0
    }

    private func rotate() {
        try? handle?.close(); handle = nil
        let fm = FileManager.default
        let base = url.deletingPathExtension().path
        try? fm.removeItem(atPath: "\(base).\(keep).log")
        if keep > 1 {
            for i in stride(from: keep - 1, through: 1, by: -1) { try? fm.moveItem(atPath: "\(base).\(i).log", toPath: "\(base).\(i + 1).log") }
        }
        try? fm.moveItem(at: url, to: URL(fileURLWithPath: "\(base).1.log"))
        open()
    }

    func write(_ data: Data) {
        queue.async {
            if self.handle == nil { self.open() }
            if self.written + UInt64(data.count) > self.maxBytes { self.rotate() }
            try? self.handle?.write(contentsOf: data)
            self.written += UInt64(data.count)
        }
    }

    func flush() { queue.sync {} }

    func line(_ s: String) {
        let f = ISO8601DateFormatter()
        write(Data("\(f.string(from: Date())) \(s)\n".utf8))
    }
}

/// One app per data folder: an exclusive lock held for the life of the process.
func acquireSingleInstanceLock(_ url: URL) -> Bool {
    let fd = Darwin.open(url.path, O_RDWR | O_CREAT | O_CLOEXEC, 0o600)
    if fd < 0 { return false }
    if flock(fd, LOCK_EX | LOCK_NB) != 0 { Darwin.close(fd); return false }
    return true   // the descriptor stays open on purpose
}

/// Is something else using 127.0.0.1:port? (bind fails, or something accepts connections there)
func portIsBusy(_ port: Int) -> Bool {
    func addr() -> sockaddr_in {
        var a = sockaddr_in()
        a.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        a.sin_family = sa_family_t(AF_INET)
        a.sin_port = in_port_t(UInt16(port).bigEndian)
        a.sin_addr.s_addr = inet_addr("127.0.0.1")
        return a
    }
    // 1. can we bind it (as uvicorn will, with SO_REUSEADDR)? The probe is closed again before step 2:
    //    a connect to a bound but not listening socket on macOS hangs until it times out.
    let s = socket(AF_INET, SOCK_STREAM, 0)
    if s < 0 { return false }
    var one: Int32 = 1
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
    var a = addr()
    let bound = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) } }
    close(s)
    if bound != 0 { return true }
    // 2. does something accept connections there (e.g. a server bound to the wildcard address)?
    let c = socket(AF_INET, SOCK_STREAM, 0)
    if c < 0 { return false }
    defer { close(c) }
    var tv = timeval(tv_sec: 1, tv_usec: 0)
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
    var b = addr()
    let connected = withUnsafePointer(to: &b) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(c, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) } }
    return connected == 0
}
