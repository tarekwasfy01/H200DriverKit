import AppKit
import SystemExtensions
import Dispatch

final class AppDelegate: NSObject, NSApplicationDelegate, OSSystemExtensionRequestDelegate {
    private let extensionID = "com.tarekwasfy.h200.driver"
    private let settingsURL = URL(string: "x-apple.systempreferences:com.apple.LoginItems-Settings.extension")!
    private let systemExtensionQueue = DispatchQueue(label: "com.tarekwasfy.h200.system-extensions",
                                                    qos: .userInitiated)
    private var window: NSWindow!
    private var activityStatus: NSTextField!
    private var installedState: NSTextField!
    private var deactivateButton: NSButton!
    private var pendingRequest: OSSystemExtensionRequest?
    private var pendingAction = "none"
    private var refreshAfterPendingRequest = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 610, height: 260),
                          styleMask: [.titled, .closable, .miniaturizable], backing: .buffered, defer: false)
        window.title = "H200 DriverKit"
        let view = NSView(frame: window.contentView!.bounds)

        let title = NSTextField(labelWithString: "H200 DriverKit Development")
        title.font = .boldSystemFont(ofSize: 17)
        title.frame = NSRect(x: 24, y: 210, width: 560, height: 25)
        view.addSubview(title)

        activityStatus = NSTextField(wrappingLabelWithString: "Ready.")
        activityStatus.frame = NSRect(x: 24, y: 132, width: 560, height: 58)
        view.addSubview(activityStatus)

        installedState = NSTextField(wrappingLabelWithString: "Checking installed extension state…")
        installedState.frame = NSRect(x: 24, y: 78, width: 560, height: 42)
        view.addSubview(installedState)

        addButton("Activate", frame: NSRect(x: 20, y: 24, width: 105, height: 32), action: #selector(activateDriver), to: view)
        deactivateButton = addButton("Deactivate", frame: NSRect(x: 132, y: 24, width: 115, height: 32), action: #selector(deactivateDriver), to: view)
        deactivateButton.isEnabled = false
        addButton("Refresh", frame: NSRect(x: 254, y: 24, width: 100, height: 32), action: #selector(refreshStatus), to: view)
        addButton("Open System Settings", frame: NSRect(x: 361, y: 24, width: 190, height: 32), action: #selector(openSettings), to: view)

        window.contentView = view
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        refreshStatus()
    }

    @discardableResult
    private func addButton(_ title: String, frame: NSRect, action: Selector, to view: NSView) -> NSButton {
        let button = NSButton(title: title, target: self, action: action)
        button.bezelStyle = .rounded
        button.frame = frame
        view.addSubview(button)
        return button
    }

    @objc private func activateDriver() {
        logEmbeddedExtension()
        submit(.activationRequest(forExtensionWithIdentifier: extensionID, queue: .main),
               action: "activation", message: "Activation requested.")
    }

    @objc private func deactivateDriver() {
        guard deactivateButton.isEnabled else {
            let version = embeddedExtensionVersion ?? "unknown"
            activityStatus.stringValue = "Build \(version) is not active. Open the host app for the active build to deactivate it."
            NSLog("H200Host refused deactivation: embedded build %@ is not enabled", version)
            return
        }
        logEmbeddedExtension()
        submit(.deactivationRequest(forExtensionWithIdentifier: extensionID, queue: .main),
               action: "deactivation", message: "Deactivation requested.")
    }

    private func submit(_ request: OSSystemExtensionRequest, action: String, message: String) {
        guard pendingRequest == nil else {
            activityStatus.stringValue = "A system-extension request is already in progress; wait for it to finish."
            NSLog("H200Host ignored overlapping %@ request id=%@", action, request.identifier)
            return
        }
        request.delegate = self
        pendingRequest = request
        pendingAction = action
        activityStatus.stringValue = message
        NSLog("H200Host submitting %@ request id=%@ bundle=%@ embeddedBuild=%@",
              action, request.identifier, Bundle.main.bundleURL.path, embeddedExtensionVersion ?? "<missing>")
        systemExtensionQueue.async {
            OSSystemExtensionManager.shared.submitRequest(request)
        }
    }

    @objc private func refreshStatus() {
        guard pendingRequest == nil else {
            refreshAfterPendingRequest = true
            return
        }
        let request = OSSystemExtensionRequest.propertiesRequest(forExtensionWithIdentifier: extensionID, queue: .main)
        request.delegate = self
        pendingRequest = request
        pendingAction = "status"
        NSLog("H200Host submitting extension status query id=%@", request.identifier)
        systemExtensionQueue.async {
            OSSystemExtensionManager.shared.submitRequest(request)
        }
    }

    @objc private func openSettings() {
        _ = NSWorkspace.shared.open(settingsURL)
        activityStatus.stringValue = "System Settings is open. Approve or change the H200 Driver Extension under General → Login Items & Extensions."
    }

    func applicationDidBecomeActive(_ notification: Notification) { refreshStatus() }

    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        NSLog("H200Host replacement existing=%@/%@ candidate=%@/%@ path=%@",
              existing.bundleShortVersion, existing.bundleVersion,
              ext.bundleShortVersion, ext.bundleVersion, ext.url.path)
        activityStatus.stringValue = "Replacing version \(existing.bundleShortVersion) with \(ext.bundleShortVersion)…"
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        NSLog("H200Host request needs user approval id=%@", request.identifier)
        activityStatus.stringValue = "Approval is required in System Settings → General → Login Items & Extensions → Extensions."
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        guard finishRequest(request) else { return }
        NSLog("H200Host %@ request completed id=%@ result=%ld", pendingAction, request.identifier, result.rawValue)
        activityStatus.stringValue = result == .willCompleteAfterReboot
            ? "macOS accepted the \(pendingAction) request. It will complete after a restart."
            : "\(pendingAction.capitalized) request completed. Refreshing the installed state…"
        refreshStatusAfterCompletion()
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        guard finishRequest(request) else { return }
        let nsError = error as NSError
        let action = pendingAction
        NSLog("H200Host %@ request failed id=%@ domain=%@ code=%ld error=%@",
              action, request.identifier, nsError.domain, nsError.code, nsError.localizedDescription)
        if nsError.domain == OSSystemExtensionErrorDomain && nsError.code == 13 {
            openSettings()
        } else {
            activityStatus.stringValue = "System-extension \(action) failed (\(nsError.domain), code \(nsError.code)): \(nsError.localizedDescription)"
        }
        refreshStatusAfterCompletion()
    }

    func request(_ request: OSSystemExtensionRequest, foundProperties properties: [OSSystemExtensionProperties]) {
        guard finishRequest(request) else { return }
        deactivateButton.isEnabled = false
        guard !properties.isEmpty else {
            NSLog("H200Host status query returned no installed extension id=%@", request.identifier)
            installedState.stringValue = "No installed H200 system extension was found."
            runDeferredRefreshIfNeeded()
            return
        }
        let states = properties.map { item -> String in
            let state = item.isUninstalling ? "uninstalling" : (item.isEnabled ? "enabled" : "disabled")
            NSLog("H200Host installed extension id=%@ version=%@/%@ state=%@ awaitingApproval=%d path=%@",
                  item.bundleIdentifier, item.bundleShortVersion, item.bundleVersion,
                  state, item.isAwaitingUserApproval, item.url.path)
            return "\(item.bundleShortVersion) (build \(item.bundleVersion)): \(state)"
        }
        let candidateVersion = embeddedExtensionVersion
        deactivateButton.isEnabled = properties.contains { item in
            item.bundleIdentifier == extensionID &&
            item.bundleVersion == candidateVersion &&
            item.isEnabled && !item.isUninstalling
        }
        installedState.stringValue = "Host build \(candidateVersion ?? "unknown"). Installed H200 DEXT: " + states.joined(separator: "; ")
        runDeferredRefreshIfNeeded()
    }

    private func finishRequest(_ request: OSSystemExtensionRequest) -> Bool {
        guard pendingRequest === request else { return false }
        pendingRequest = nil
        return true
    }

    private func runDeferredRefreshIfNeeded() {
        guard refreshAfterPendingRequest else { return }
        refreshAfterPendingRequest = false
        refreshStatus()
    }

    private func refreshStatusAfterCompletion() {
        refreshAfterPendingRequest = false
        refreshStatus()
    }

    private func logEmbeddedExtension() {
        let dextURL = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Library/SystemExtensions", isDirectory: true)
            .appendingPathComponent(extensionID + ".dext", isDirectory: true)
        let infoURL = dextURL.appendingPathComponent("Info.plist")
        do {
            let data = try Data(contentsOf: infoURL)
            let value = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
            let info = value as? [String: Any] ?? [:]
            NSLog("H200Host embedded DEXT path=%@ id=%@ type=%@ version=%@",
                  dextURL.path,
                  info["CFBundleIdentifier"] as? String ?? "<missing>",
                  info["CFBundlePackageType"] as? String ?? "<missing>",
                  info["CFBundleVersion"] as? String ?? "<missing>")
        } catch {
            NSLog("H200Host could not read embedded DEXT Info.plist path=%@ error=%@",
                  infoURL.path, error.localizedDescription)
        }
    }

    private var embeddedExtensionVersion: String? {
        let infoURL = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Library/SystemExtensions", isDirectory: true)
            .appendingPathComponent(extensionID + ".dext", isDirectory: true)
            .appendingPathComponent("Info.plist")
        guard let data = try? Data(contentsOf: infoURL),
              let value = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let info = value as? [String: Any] else { return nil }
        return info["CFBundleVersion"] as? String
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.setActivationPolicy(.regular)
app.delegate = delegate
app.run()
