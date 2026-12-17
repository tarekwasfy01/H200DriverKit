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
    private var pendingRequest: OSSystemExtensionRequest?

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
        addButton("Deactivate", frame: NSRect(x: 132, y: 24, width: 115, height: 32), action: #selector(deactivateDriver), to: view)
        addButton("Refresh", frame: NSRect(x: 254, y: 24, width: 100, height: 32), action: #selector(refreshStatus), to: view)
        addButton("Open System Settings", frame: NSRect(x: 361, y: 24, width: 190, height: 32), action: #selector(openSettings), to: view)

        window.contentView = view
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        refreshStatus()
    }

    private func addButton(_ title: String, frame: NSRect, action: Selector, to view: NSView) {
        let button = NSButton(title: title, target: self, action: action)
        button.bezelStyle = .rounded
        button.frame = frame
        view.addSubview(button)
    }

    @objc private func activateDriver() {
        submit(.activationRequest(forExtensionWithIdentifier: extensionID, queue: .main),
               message: "Activation requested.")
    }

    @objc private func deactivateDriver() {
        submit(.deactivationRequest(forExtensionWithIdentifier: extensionID, queue: .main),
               message: "Deactivation requested.")
    }

    private func submit(_ request: OSSystemExtensionRequest, message: String) {
        guard pendingRequest == nil else {
            activityStatus.stringValue = "A system-extension request is already in progress."
            return
        }
        request.delegate = self
        pendingRequest = request
        activityStatus.stringValue = message
        systemExtensionQueue.async {
            OSSystemExtensionManager.shared.submitRequest(request)
        }
    }

    @objc private func refreshStatus() {
        let request = OSSystemExtensionRequest.propertiesRequest(forExtensionWithIdentifier: extensionID, queue: .main)
        request.delegate = self
        systemExtensionQueue.async {
            OSSystemExtensionManager.shared.submitRequest(request)
        }
    }

    @objc private func openSettings() {
        _ = NSWorkspace.shared.open(settingsURL)
        activityStatus.stringValue = "System Settings is open. To disable the H200 DEXT, turn off H200Host Driver Suffix under General → Login Items & Extensions → Extensions."
    }

    func applicationDidBecomeActive(_ notification: Notification) { refreshStatus() }

    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        activityStatus.stringValue = "Replacing version \(existing.bundleShortVersion) with \(ext.bundleShortVersion)…"
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        activityStatus.stringValue = "Approval is required in System Settings → General → Login Items & Extensions → Extensions."
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        pendingRequest = nil
        activityStatus.stringValue = result == .willCompleteAfterReboot
            ? "macOS accepted the request. It will complete after a restart."
            : "Request completed. Refreshing the installed state…"
        refreshStatus()
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        guard pendingRequest === request else { return }
        pendingRequest = nil
        let nsError = error as NSError
        if nsError.domain == OSSystemExtensionErrorDomain && nsError.code == 13 {
            openSettings()
        } else {
            activityStatus.stringValue = "System-extension request failed (\(nsError.domain), code \(nsError.code)): \(nsError.localizedDescription)"
        }
        refreshStatus()
    }

    func request(_ request: OSSystemExtensionRequest, foundProperties properties: [OSSystemExtensionProperties]) {
        guard !properties.isEmpty else {
            installedState.stringValue = "No installed H200 system extension was found."
            return
        }
        let states = properties.map { item -> String in
            let state = item.isUninstalling ? "uninstalling" : (item.isEnabled ? "enabled" : "disabled")
            return "\(item.bundleShortVersion) (build \(item.bundleVersion)): \(state)"
        }
        installedState.stringValue = "Installed H200 DEXT: " + states.joined(separator: "; ")
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.setActivationPolicy(.regular)
app.delegate = delegate
app.run()
