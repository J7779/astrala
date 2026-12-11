import AppKit
import ServiceManagement
import UserNotifications

enum ServerState: Equatable {
    case stopped, starting, running, stopping, notResponding
    case portBusy
    case restarting(Int)
    case failed

    var icon: IconState {
        switch self {
        case .running: return .running
        case .starting, .stopping, .restarting, .notResponding: return .starting
        case .portBusy, .failed: return .error
        case .stopped: return .stopped
        }
    }
    var key: String {
        switch self {
        case .stopped: return "stopped"; case .starting: return "starting"; case .running: return "running"
        case .stopping: return "stopping"; case .notResponding: return "not_responding"; case .portBusy: return "port_busy"
        case .restarting: return "restarting"; case .failed: return "failed"
        }
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    let paths = AppPaths.current()
    lazy var prefs = Prefs(paths: paths)
    lazy var serverLog = LogWriter(url: paths.serverLog)
    lazy var appLog = LogWriter(url: paths.appLog, maxBytes: 1024 * 1024)
    lazy var server = ServerProcess(log: serverLog, appLog: appLog)

    var statusItem: NSStatusItem!
    let menu = NSMenu()
    var state: ServerState = .stopped { didSet { if state != oldValue { stateChanged() } } }
    var activePort = Prefs.defaultPort          // port of the running server (a changed setting applies at restart)
    var userStopped = false
    var crashCount = 0
    let maxRestarts = 3
    var healthTimer: Timer?
    var healthFailures = 0
    var runningSince: Date?
    var openBrowserOnReady = false
    var modelLine: String?
    var generating = false
    var awakeActivity: NSObjectProtocol?
    var serverVersion: String?
    var quitting = false
    var signalSources: [DispatchSourceSignal] = []
    let session: URLSession = {
        let c = URLSessionConfiguration.ephemeral
        c.timeoutIntervalForRequest = 2; c.timeoutIntervalForResource = 3
        c.connectionProxyDictionary = [:]   // loopback only; never through a proxy
        return URLSession(configuration: c)
    }()

    // MARK: launch

    func applicationDidFinishLaunching(_ note: Notification) {
        signal(SIGPIPE, SIG_IGN)
        guard acquireSingleInstanceLock(paths.lockFile) else {
            appLog.line("another Astrala menu bar app is already running for \(paths.support.path); exiting")
            appLog.flush()
            exit(0)
        }
        appLog.line("app started pid=\(getpid()) test=\(paths.testMode)")
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        statusItem.button?.image = StatusIcon.image(.stopped)
        statusItem.button?.setAccessibilityLabel(L.stateForVoiceOver(L.stopped))
        menu.delegate = self
        menu.autoenablesItems = false
        statusItem.menu = menu   // a click opens the menu; "Open Astrala" is its first item
        rebuildMenu()
        installSignals()
        if !paths.testMode {
            UNUserNotificationCenter.current().requestAuthorization(options: [.alert]) { _, _ in }
        }
        let atLogin = launchedAsLoginItem()
        if atLogin { appLog.line("opened at login: the browser stays closed") }
        if prefs.startOnOpen {
            // Opened by macOS at login: run quietly in the menu bar. The browser opens only when the person opens the app.
            openBrowserOnReady = prefs.openBrowserWhenReady && !atLogin
            startServer()
        } else {
            stateChanged()
        }
        if !atLogin && !paths.testMode && !prefs.askedAboutLogin {
            prefs.askedAboutLogin = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in self?.offerOpenAtLogin() }
        }
    }

    /// True when macOS started the app as a login item (not a click in Finder, Spotlight or the Dock).
    func launchedAsLoginItem() -> Bool {
        if ProcessInfo.processInfo.environment["ASTRALA_APP_LOGIN_LAUNCH"] == "1" { return true }   // tests
        guard let ev = NSAppleEventManager.shared().currentAppleEvent, ev.eventID == kAEOpenApplication else { return false }
        return ev.paramDescriptor(forKeyword: keyAEPropData)?.enumCodeValue == keyAELaunchedAsLogInItem
    }

    /// Asked once, on the first launch by hand. Nothing is registered without a yes.
    func offerOpenAtLogin() {
        guard SMAppService.mainApp.status != .enabled else { return }
        NSApp.activate(ignoringOtherApps: true)
        let a = NSAlert()
        a.messageText = L.loginOfferTitle
        a.informativeText = L.loginOfferText
        a.addButton(withTitle: L.loginOfferYes); a.addButton(withTitle: L.loginOfferNo)
        if a.runModal() == .alertFirstButtonReturn { toggleLogin() }
    }

    /// Quit stops the server first. No nested run loop (.terminateLater): the server is stopped in the background,
    /// then terminate is called again and answered with .terminateNow.
    var serverStoppedForQuit = false
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if serverStoppedForQuit || !server.isRunning {
            healthTimer?.invalidate()
            if state != .stopped && state != .portBusy { state = .stopped }
            writeState()
            appLog.line("app quit")
            return .terminateNow
        }
        guard !quitting else { return .terminateCancel }
        quitting = true
        userStopped = true
        healthTimer?.invalidate()
        state = .stopping
        server.stop { [weak self] in
            self?.serverStoppedForQuit = true
            self?.state = .stopped
            NSApp.terminate(nil)
        }
        return .terminateCancel
    }

    /// SIGTERM/SIGINT quit cleanly. In test mode only: SIGUSR1 stop, SIGUSR2 start, SIGHUP restart.
    func installSignals() {
        let quit: () -> Void = { RunLoop.main.perform { NSApp.terminate(nil) } }   // not from inside a main-queue block
        var sigs: [(Int32, () -> Void)] = [(SIGTERM, quit), (SIGINT, quit)]
        if paths.testMode {
            sigs += [(SIGUSR1, { [weak self] in self?.stopServer() }),
                     (SIGUSR2, { [weak self] in self?.startServer() }),
                     (SIGHUP, { [weak self] in self?.restartServer() })]
        }
        for (s, action) in sigs {
            signal(s, SIG_IGN)
            let src = DispatchSource.makeSignalSource(signal: s, queue: .main)
            src.setEventHandler(handler: action)
            src.resume()
            signalSources.append(src)
        }
    }

    // MARK: server control

    @objc func startServer() {
        guard !server.isRunning, !quitting else { return }
        userStopped = false
        let port = prefs.port
        activePort = port
        if portIsBusy(port) {
            appLog.line("port \(port) is busy; not starting")
            state = .portBusy
            return
        }
        guard paths.serverPresent else {
            appLog.line(L.missingRuntime)
            state = .failed
            return
        }
        do {
            try server.start(paths: paths, port: port, loadModel: prefs.loadModelAtStart) { [weak self] status in
                self?.serverExited(status)
            }
        } catch {
            appLog.line("could not start the server: \(error)")
            state = .failed
            return
        }
        healthFailures = 0
        state = .starting
        healthTimer?.invalidate()
        healthTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in self?.poll() }
    }

    @objc func stopServer() {
        userStopped = true
        crashCount = 0
        guard server.isRunning else { state = .stopped; return }
        state = .stopping
        server.stop { [weak self] in
            guard let self else { return }
            if !self.server.isRunning { self.state = .stopped }
        }
    }

    @objc func restartServer() {
        crashCount = 0
        if server.isRunning {
            userStopped = true
            state = .stopping
            server.stop { [weak self] in self?.startServer() }
        } else {
            startServer()
        }
    }

    func serverExited(_ status: Int32) {
        healthTimer?.invalidate(); healthTimer = nil
        endAwake()
        modelLine = nil
        if userStopped || quitting {
            if state != .stopping { state = .stopped }
            return
        }
        if let since = runningSince, Date().timeIntervalSince(since) > 120 { crashCount = 0 }   // a long healthy run resets the count
        runningSince = nil
        crashCount += 1
        if crashCount <= maxRestarts {
            if crashCount == 1 { notify(L.notifyStoppedTitle, L.notifyRestarting) }
            state = .restarting(crashCount)
            let delay = pow(2.0, Double(crashCount))   // 2, 4, 8 seconds
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                guard let self, case .restarting = self.state else { return }
                self.startServer()
            }
        } else {
            state = .failed
            notify(L.notifyStoppedTitle, L.notifyGaveUp)
        }
    }

    // MARK: health

    func url(_ path: String) -> URL { URL(string: "http://127.0.0.1:\(activePort)\(path)")! }

    func poll() {
        guard server.isRunning else { return }
        session.dataTask(with: url("/healthz")) { [weak self] data, resp, _ in
            let ok = (resp as? HTTPURLResponse)?.statusCode == 200
            DispatchQueue.main.async { self?.healthResult(ok) }
        }.resume()
    }

    func healthResult(_ ok: Bool) {
        guard server.isRunning, state != .stopping else { return }
        if ok {
            healthFailures = 0
            if state != .running {
                state = .running
                runningSince = Date()
                healthTimer?.invalidate()
                healthTimer = Timer.scheduledTimer(withTimeInterval: 4.0, repeats: true) { [weak self] _ in self?.poll() }
                fetchReady()
                if openBrowserOnReady && !paths.testMode { openWeb("/") }
                openBrowserOnReady = false
            }
            fetchStatus()
        } else if state == .running {
            healthFailures += 1
            if healthFailures >= 3 { state = .notResponding }   // e.g. the server is restarting itself
        } else if state == .notResponding {
            healthFailures += 1
        }
        if state == .notResponding && healthFailures == 3 {
            healthTimer?.invalidate()
            healthTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in self?.poll() }
        }
    }

    func fetchReady() {
        session.dataTask(with: url("/readyz")) { [weak self] data, _, _ in
            let v = (data.flatMap { try? JSONSerialization.jsonObject(with: $0) } as? [String: Any])?["version"] as? String
            DispatchQueue.main.async { self?.serverVersion = v }
        }.resume()
    }

    /// Read-only: the loaded model and whether a generation is running.
    func fetchStatus() {
        session.dataTask(with: url("/api/status")) { [weak self] data, resp, _ in
            guard (resp as? HTTPURLResponse)?.statusCode == 200,
                  let d = data, let j = (try? JSONSerialization.jsonObject(with: d)) as? [String: Any] else { return }
            let loaded = (j["loaded"] as? [[String: Any]]) ?? []
            let gen = (j["generating"] as? Bool ?? false) || loaded.contains { $0["generating"] as? Bool ?? false }
            let name = (loaded.first?["model"] as? String) ?? (j["name"] as? String)
            DispatchQueue.main.async {
                guard let self else { return }
                self.generating = gen
                self.modelLine = name.map { L.model($0, generating: gen) } ?? L.noModel
                if gen && self.prefs.keepAwake { self.beginAwake() } else { self.endAwake() }
                self.writeState()
            }
        }.resume()
    }

    func beginAwake() {
        guard awakeActivity == nil else { return }
        awakeActivity = ProcessInfo.processInfo.beginActivity(options: [.idleSystemSleepDisabled], reason: "Astrala is generating")
    }

    func endAwake() {
        if let a = awakeActivity { ProcessInfo.processInfo.endActivity(a); awakeActivity = nil }
    }

    // MARK: state → UI

    var stateText: String {
        switch state {
        case .running: return L.running("http://127.0.0.1:\(activePort)")
        case .starting: return L.starting
        case .stopping: return L.stopping
        case .stopped: return L.stopped
        case .notResponding: return L.notResponding
        case .portBusy: return L.portBusy(activePort)
        case .restarting(let n): return L.restarting(n, maxRestarts)
        case .failed: return L.stoppedUnexpectedly
        }
    }

    func stateChanged() {
        statusItem?.button?.image = StatusIcon.image(state.icon)
        statusItem?.button?.setAccessibilityLabel(L.stateForVoiceOver(stateText))
        statusItem?.button?.toolTip = stateText
        appLog.line("state: \(state.key)")
        rebuildMenu()
        writeState()
    }

    /// Test mode only: the app's state as JSON in the test data folder.
    func writeState() {
        guard paths.testMode else { return }
        let b = statusItem?.button
        let info: [String: Any] = [
            "state": state.key, "text": stateText, "port": activePort, "app_pid": Int(getpid()), "server_pid": Int(server.pid),
            "model_line": modelLine ?? "", "generating": generating,
            "status_item": ["exists": statusItem != nil, "visible": statusItem?.isVisible ?? false,
                            "has_window": b?.window != nil, "accessibility_label": b?.accessibilityLabel() ?? "",
                            "image_is_template": b?.image?.isTemplate ?? false],
            "menu": menu.items.map { $0.isSeparatorItem ? "-" : $0.title },
        ]
        if let d = try? JSONSerialization.data(withJSONObject: info, options: [.prettyPrinted, .sortedKeys]) {
            try? d.write(to: paths.stateFile, options: .atomic)
        }
    }

    func item(_ title: String, _ action: Selector?, key: String = "", enabled: Bool = true, checked: Bool = false) -> NSMenuItem {
        let i = NSMenuItem(title: title, action: action, keyEquivalent: key)
        i.target = self
        i.isEnabled = enabled
        i.state = checked ? .on : .off
        i.setAccessibilityLabel(title)
        return i
    }

    func menuWillOpen(_ menu: NSMenu) { rebuildMenu() }

    func rebuildMenu() {
        menu.removeAllItems()
        let running = state == .running
        menu.addItem(item(L.openAstrala, #selector(openAstrala), key: "o", enabled: running || state == .notResponding))
        menu.addItem(item(stateText, nil, enabled: false))
        if state == .portBusy { menu.addItem(item(L.chooseAnotherPort, #selector(choosePort))) }
        if running, let m = modelLine { menu.addItem(item(m, nil, enabled: false)) }
        menu.addItem(.separator())
        let alive = server.isRunning
        menu.addItem(item(L.start, #selector(startServer), enabled: !alive && state != .stopping))
        menu.addItem(item(L.stop, #selector(stopServer), enabled: alive && state != .stopping))
        menu.addItem(item(L.restart, #selector(restartServer), enabled: state != .stopping))
        menu.addItem(.separator())

        let settings = NSMenu()
        settings.autoenablesItems = false
        settings.addItem(item(L.portItem(prefs.port), #selector(choosePort)))
        settings.addItem(item(L.startOnOpen, #selector(toggleStartOnOpen), checked: prefs.startOnOpen))
        settings.addItem(item(L.loadModelAtStart, #selector(toggleLoadModel), checked: prefs.loadModelAtStart))
        let login = SMAppService.mainApp.status
        settings.addItem(item(login == .requiresApproval ? L.openAtLoginNeedsApproval : L.openAtLogin, #selector(toggleLogin),
                              checked: login == .enabled))
        settings.addItem(item(L.openBrowserWhenReady, #selector(toggleOpenBrowser), checked: prefs.openBrowserWhenReady))
        settings.addItem(item(L.keepAwake, #selector(toggleKeepAwake), checked: prefs.keepAwake))
        settings.addItem(.separator())
        settings.addItem(item(L.allowNetwork, #selector(openNetworkSettings), enabled: running))
        let s = item(L.settings, nil)
        s.submenu = settings
        menu.addItem(s)
        menu.addItem(item(L.showDataFolder, #selector(showDataFolder)))
        menu.addItem(item(L.showLog, #selector(showLog)))
        menu.addItem(.separator())
        menu.addItem(item(L.about, #selector(about)))
        menu.addItem(item(L.checkUpdates, #selector(checkUpdates), enabled: running))
        menu.addItem(.separator())
        menu.addItem(item(L.quit, #selector(quit), key: "q"))
    }

    // MARK: actions

    /// Only URLs the app builds itself, always on 127.0.0.1.
    func openWeb(_ pathAndFragment: String) { NSWorkspace.shared.open(url(pathAndFragment)) }

    @objc func openAstrala() { openWeb("/") }
    @objc func openNetworkSettings() { openWeb("/#/settings/network") }
    @objc func checkUpdates() { openWeb("/#/settings/updates") }
    @objc func showDataFolder() { NSWorkspace.shared.open(paths.support) }
    @objc func showLog() {
        if FileManager.default.fileExists(atPath: paths.serverLog.path) { NSWorkspace.shared.activateFileViewerSelecting([paths.serverLog]) }
        else { NSWorkspace.shared.open(paths.logs) }
    }
    @objc func quit() { NSApp.terminate(nil) }

    @objc func toggleStartOnOpen() { prefs.startOnOpen.toggle(); rebuildMenu() }
    @objc func toggleLoadModel() { prefs.loadModelAtStart.toggle(); rebuildMenu() }
    @objc func toggleOpenBrowser() { prefs.openBrowserWhenReady.toggle(); rebuildMenu() }
    @objc func toggleKeepAwake() { prefs.keepAwake.toggle(); if !prefs.keepAwake { endAwake() }; rebuildMenu() }

    @objc func toggleLogin() {
        guard !paths.testMode else { return }
        let svc = SMAppService.mainApp
        if svc.status == .requiresApproval {     // macOS wants the person to allow it: show them where
            SMAppService.openSystemSettingsLoginItems()
            return
        }
        do {
            if svc.status == .enabled { try svc.unregister() } else { try svc.register() }
            appLog.line("open at login: \(svc.status == .enabled ? "on" : (svc.status == .requiresApproval ? "needs approval" : "off"))")
            if svc.status == .requiresApproval { SMAppService.openSystemSettingsLoginItems() }
        } catch {
            alert(L.loginItemFailed, "\(L.loginItemHint)\n\n\(error.localizedDescription)")
        }
        rebuildMenu()
    }

    @objc func choosePort() {
        NSApp.activate(ignoringOtherApps: true)
        let a = NSAlert()
        a.messageText = L.portTitle
        a.informativeText = L.portMessage
        let field = NSTextField(frame: NSRect(x: 0, y: 0, width: 120, height: 24))
        field.stringValue = String(prefs.port)
        field.setAccessibilityLabel(L.portTitle)
        a.accessoryView = field
        a.addButton(withTitle: L.ok); a.addButton(withTitle: L.cancel)
        a.window.initialFirstResponder = field
        while a.runModal() == .alertFirstButtonReturn {
            if let p = Prefs.validPort(field.stringValue) {
                prefs.port = p
                if server.isRunning || state == .portBusy || state == .failed { restartServer() }
                rebuildMenu()
                return
            }
            a.informativeText = "\(L.portInvalid)\n\n\(L.portMessage)"
        }
    }

    @objc func about() {
        var info: [String: String] = [:]
        if let d = try? Data(contentsOf: paths.buildInfo), let j = (try? JSONSerialization.jsonObject(with: d)) as? [String: Any] {
            for (k, v) in j { if let s = v as? String { info[k] = s } }
        }
        let v = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        alert(L.appName, L.aboutText(version: v, build: info, server: serverVersion))
    }

    func alert(_ title: String, _ text: String) {
        NSApp.activate(ignoringOtherApps: true)
        let a = NSAlert()
        a.messageText = title
        a.informativeText = text
        a.addButton(withTitle: L.ok)
        a.runModal()
    }

    func notify(_ title: String, _ body: String) {
        appLog.line("notify: \(title) — \(body)")
        guard !paths.testMode else { return }
        let c = UNMutableNotificationContent()
        c.title = title; c.body = body
        UNUserNotificationCenter.current().add(UNNotificationRequest(identifier: UUID().uuidString, content: c, trigger: nil))
    }
}
