import Foundation
import Darwin

/// A process seen in the server's tree: kept so it can be stopped even after it is re-parented to launchd.
struct ProcInfo: Hashable {
    let pid: pid_t
    let pgid: pid_t
    let name: String
}

enum ProcTable {
    /// Every process of this user: pid → (ppid, pgid, name).
    static func snapshot() -> [pid_t: (ppid: pid_t, pgid: pid_t, name: String)] {
        var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_UID, Int32(getuid())]
        var size = 0
        guard sysctl(&mib, 4, nil, &size, nil, 0) == 0 else { return [:] }
        let count = size / MemoryLayout<kinfo_proc>.stride + 32
        var buf = [kinfo_proc](repeating: kinfo_proc(), count: count)
        size = count * MemoryLayout<kinfo_proc>.stride
        guard sysctl(&mib, 4, &buf, &size, nil, 0) == 0 else { return [:] }
        var out: [pid_t: (ppid: pid_t, pgid: pid_t, name: String)] = [:]
        for kp in buf.prefix(size / MemoryLayout<kinfo_proc>.stride) {
            var comm = kp.kp_proc.p_comm; let commSize = MemoryLayout.size(ofValue: comm)
            let name = withUnsafePointer(to: &comm) { $0.withMemoryRebound(to: CChar.self, capacity: commSize) { String(cString: $0) } }
            out[kp.kp_proc.p_pid] = (kp.kp_eproc.e_ppid, kp.kp_eproc.e_pgid, name)
        }
        return out
    }

    /// The root and all its descendants (children started in their own session included).
    static func tree(of root: pid_t) -> Set<ProcInfo> {
        let t = snapshot()
        var result: Set<ProcInfo> = []
        var frontier: [pid_t] = [root]
        var seen: Set<pid_t> = []
        while let p = frontier.popLast() {
            guard !seen.contains(p), let e = t[p] else { continue }
            seen.insert(p)
            result.insert(ProcInfo(pid: p, pgid: e.pgid, name: e.name))
            for (cpid, ce) in t where ce.ppid == p { frontier.append(cpid) }
        }
        return result
    }

    /// Still the same process we recorded (same group and name), so a reused pid is never signalled.
    static func alive(_ p: ProcInfo, in t: [pid_t: (ppid: pid_t, pgid: pid_t, name: String)]) -> Bool {
        guard let e = t[p.pid] else { return false }
        return e.pgid == p.pgid && e.name == p.name
    }
}

extension AppPaths {
    /// The C++ server (astrala-pack bundles); there is no Python server and no bundled Python any more.
    var cppServer: URL { resources.deletingLastPathComponent().appendingPathComponent("MacOS/astrala-server") }
    var usesCppServer: Bool { FileManager.default.isExecutableFile(atPath: cppServer.path) }
    /// The C++ helper programs: interpreter, custom_tool, template, browser (Contents/Helpers).
    var helpersDir: URL { resources.deletingLastPathComponent().appendingPathComponent("Helpers", isDirectory: true) }
    /// What start() needs: the C++ server.
    var serverPresent: Bool { usesCppServer }
}

/// Starts the bundled server as a child in its own process group and stops it and everything it started.
final class ServerProcess {
    private(set) var pid: pid_t = 0
    private var exitSource: DispatchSourceProcess?
    private var reader: FileHandle?
    private let log: LogWriter
    private let appLog: LogWriter

    init(log: LogWriter, appLog: LogWriter) { self.log = log; self.appLog = appLog }

    var isRunning: Bool { pid > 0 }

    /// Minimal environment: no inherited secrets, data and engines outside the bundle.
    static func childEnvironment(paths: AppPaths) -> [String: String] {
        let env = ProcessInfo.processInfo.environment
        var out: [String: String] = [
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": env["HOME"] ?? NSHomeDirectory(),
            "LANG": "en_US.UTF-8",
            "ASTRALA_DATA": paths.support.path,
            "ASTRALA_MODELS": paths.support.appendingPathComponent("models").path,
            "ASTRALA_ENGINES_RUNTIMES": paths.support.appendingPathComponent("engines/runtimes").path,
            "ASTRALA_BUNDLED": "1",
            // the bundle is read-only: the default agent folder and the image / 3D engines live in Application Support
            "ASTRALA_WORKSPACE": paths.support.appendingPathComponent("workspace").path,
            "ASTRALA_ENGINES": paths.support.appendingPathComponent("engines").path,
            "ASTRALA_PARENT_PID": String(ProcessInfo.processInfo.processIdentifier),
        ]
        for k in ["USER", "LOGNAME", "TMPDIR", "HF_HOME", "HF_HUB_CACHE"] { if let v = env[k] { out[k] = v } }
        // the C++ server: its program files, and the folder of the helper programs; the engine programs (llama-server,
        // whisper-server, sd-cli, ace-server) are found by the server in Contents/Resources/engines
        out["ASTRALA_ROOT"] = paths.codeDir.path
        out["ASTRALA_HELPERS_DIR"] = paths.helpersDir.path
        return out
    }

    static func arguments(paths: AppPaths, port: Int, loadModel: Bool) -> [String] {
        var a = [paths.cppServer.path, "--host", "127.0.0.1", "--port", String(port)]
        if !loadModel { a.append("--no-load") }
        return a
    }

    func start(paths: AppPaths, port: Int, loadModel: Bool, onExit: @escaping (Int32) -> Void) throws {
        var fds: [Int32] = [0, 0]
        guard pipe(&fds) == 0 else { throw NSError(domain: "astrala", code: Int(errno)) }
        let (rd, wr) = (fds[0], fds[1])
        _ = fcntl(rd, F_SETFD, FD_CLOEXEC)

        var attr: posix_spawnattr_t?
        posix_spawnattr_init(&attr)
        defer { posix_spawnattr_destroy(&attr) }
        posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK))
        posix_spawnattr_setpgroup(&attr, 0)
        var none = sigset_t(); sigemptyset(&none)
        posix_spawnattr_setsigmask(&attr, &none)
        var all = sigset_t(); sigfillset(&all)
        posix_spawnattr_setsigdefault(&attr, &all)

        var fa: posix_spawn_file_actions_t?
        posix_spawn_file_actions_init(&fa)
        defer { posix_spawn_file_actions_destroy(&fa) }
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0)
        posix_spawn_file_actions_adddup2(&fa, wr, 1)
        posix_spawn_file_actions_adddup2(&fa, wr, 2)
        posix_spawn_file_actions_addchdir(&fa, paths.support.path)

        let args = ServerProcess.arguments(paths: paths, port: port, loadModel: loadModel)
        let env = ServerProcess.childEnvironment(paths: paths).map { "\($0.key)=\($0.value)" }.sorted()
        var cargs = args.map { strdup($0) } + [nil]
        var cenv = env.map { strdup($0) } + [nil]
        defer { cargs.forEach { free($0) }; cenv.forEach { free($0) } }

        var child: pid_t = 0
        let rc = posix_spawn(&child, args[0], &fa, &attr, &cargs, &cenv)
        close(wr)
        if rc != 0 {
            close(rd)
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(rc))
        }
        pid = child
        appLog.line("server started pid=\(child) port=\(port)")
        log.line("---- Astrala menu bar app: server started (pid \(child), port \(port)) ----")

        let h = FileHandle(fileDescriptor: rd, closeOnDealloc: true)
        h.readabilityHandler = { [weak self] fh in
            let d = fh.availableData
            if d.isEmpty { fh.readabilityHandler = nil; return }
            self?.log.write(d)
        }
        reader = h

        let src = DispatchSource.makeProcessSource(identifier: child, eventMask: .exit, queue: .main)
        src.setEventHandler { [weak self] in
            guard let self else { return }
            var status: Int32 = 0
            waitpid(child, &status, 0)
            self.exitSource?.cancel(); self.exitSource = nil
            if self.pid == child { self.pid = 0 }
            self.appLog.line("server pid=\(child) exited status=\(status)")
            onExit(status)
        }
        exitSource = src
        src.resume()
        // the child may already be gone before the source was armed
        if kill(child, 0) != 0 && errno == ESRCH { src.cancel(); exitSource = nil; pid = 0; onExit(-1) }
    }

    /// SIGTERM to the server's group, wait, then SIGKILL the group and anything it started that is still alive.
    /// Runs off the main thread; `done` is called on the main queue.
    func stop(grace: TimeInterval = 10, done: @escaping () -> Void) {
        let root = pid
        guard root > 0 else { done(); return }
        let appLog = self.appLog
        DispatchQueue.global(qos: .userInitiated).async {
            var known = ProcTable.tree(of: root)
            kill(-root, SIGTERM)
            let deadline = Date().addingTimeInterval(grace)
            var serverGone = false
            while Date() < deadline {
                if !serverGone {
                    known.formUnion(ProcTable.tree(of: root))
                    serverGone = kill(root, 0) != 0
                }
                let t = ProcTable.snapshot()
                if known.allSatisfy({ !ProcTable.alive($0, in: t) }) { break }
                if serverGone {
                    // the server is gone but something it started is still here: ask it to stop, then force it
                    for p in known where ProcTable.alive(p, in: t) { kill(p.pid, SIGTERM) }
                }
                usleep(200_000)
            }
            let t = ProcTable.snapshot()
            var forced: [String] = []
            for p in known where ProcTable.alive(p, in: t) {
                if p.pgid == p.pid { kill(-p.pid, SIGKILL) }
                kill(p.pid, SIGKILL)
                forced.append("\(p.name)(\(p.pid))")
            }
            if !forced.isEmpty { appLog.line("forced to stop: \(forced.joined(separator: ", "))") }
            DispatchQueue.main.async { done() }
        }
    }
}
