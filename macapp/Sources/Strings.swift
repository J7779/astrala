import Foundation

/// Every user-visible English string of the menu bar app, in one place.
enum L {
    static let appName = "Astrala"
    static let openAstrala = "Open Astrala"
    static func running(_ url: String) -> String { "Astrala is running on \(url)" }
    static let starting = "Starting…"
    static let stopping = "Stopping…"
    static let stopped = "Stopped"
    static let stoppedUnexpectedly = "Stopped unexpectedly — see log"
    static func restarting(_ attempt: Int, _ max: Int) -> String { "Stopped unexpectedly — restarting (\(attempt) of \(max))…" }
    static func portBusy(_ port: Int) -> String { "Port \(port) is used by another program" }
    static let chooseAnotherPort = "Choose Another Port…"
    static let notResponding = "Not responding — waiting…"
    static let noModel = "No model loaded"
    static func model(_ name: String, generating: Bool) -> String { generating ? "Model: \(name) · generating" : "Model: \(name)" }
    static let start = "Start Server"
    static let stop = "Stop Server"
    static let restart = "Restart Server"
    static let settings = "Settings"
    static func portItem(_ port: Int) -> String { "Port: \(port)…" }
    static let startOnOpen = "Start the Server When Astrala Opens"
    static let loadModelAtStart = "Load the Default Model at Start"
    static let openAtLogin = "Start Astrala When I Log In to This Mac"
    static let openAtLoginNeedsApproval = "Start at Login: Allow It in System Settings…"
    static let loginOfferTitle = "Start Astrala when you log in?"
    static let loginOfferText = "Astrala can open by itself each time you log in to this Mac and wait quietly in the menu bar, so your models and agents are always available. You can change this at any time under Settings in the Astrala menu."
    static let loginOfferYes = "Start at Login"
    static let loginOfferNo = "Not Now"
    static let openBrowserWhenReady = "Open the Browser When the Server Is Ready"
    static let keepAwake = "Keep the Mac Awake While a Model Is Generating"
    static let allowNetwork = "Allow Other Devices on My Network…"
    static let showDataFolder = "Show Data Folder"
    static let showLog = "Show Log"
    static let about = "About Astrala"
    static let checkUpdates = "Check for Updates…"
    static let quit = "Quit Astrala"
    static let ok = "OK"
    static let cancel = "Cancel"
    static let portTitle = "Server port"
    static let portMessage = "A number from 1024 to 65535. The server always listens on this Mac only (127.0.0.1). The server restarts to apply it."
    static let portInvalid = "Enter a number from 1024 to 65535."
    static let loginItemFailed = "Astrala could not change “Open at Login”."
    static let loginItemHint = "Move Astrala to the Applications folder and open it from there, then try again."
    static let notifyStoppedTitle = "Astrala stopped unexpectedly"
    static let notifyRestarting = "Restarting the server…"
    static let notifyGaveUp = "The server stopped several times and was not restarted. Choose Show Log in the Astrala menu."
    static let missingRuntime = "This copy of Astrala is incomplete (the bundled server is missing)."
    static let accessibilityPrefix = "Astrala"
    static func stateForVoiceOver(_ s: String) -> String { "Astrala, \(s)" }
    static func aboutText(version: String, build: [String: String], server: String?) -> String {
        var lines = ["Version \(version)"]
        if let server { lines.append("Server \(server)") }
        for key in ["mlx"] {
            if let v = build[key] { lines.append("\(key) \(v)") }
        }
        lines.append("Apple silicon only. Data: ~/Library/Application Support/Astrala")
        return lines.joined(separator: "\n")
    }
}
