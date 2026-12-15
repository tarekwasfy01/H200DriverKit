import AppKit
import SystemExtensions

final class AppDelegate: NSObject, NSApplicationDelegate, OSSystemExtensionRequestDelegate {
    private var window: NSWindow!
    private var status: NSTextField!
    func applicationDidFinishLaunching(_ notification: Notification) {
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 470, height: 190),
                          styleMask: [.titled, .closable, .miniaturizable], backing: .buffered, defer: false)
        window.title = "H200 DriverKit"
        let view = NSView(frame: window.contentView!.bounds)
        let title = NSTextField(labelWithString: "H200 DriverKit Development")
        title.font = .boldSystemFont(ofSize: 17)
        title.frame = NSRect(x: 24, y: 138, width: 420, height: 25)
        view.addSubview(title)
        status = NSTextField(wrappingLabelWithString: "Experimental build. Activation is manual.")
        status.frame = NSRect(x: 24, y: 72, width: 420, height: 56)
        view.addSubview(status)
        let activate = NSButton(title: "Activate", target: self, action: #selector(activateDriver))
        activate.bezelStyle = .rounded
        activate.frame = NSRect(x: 20, y: 24, width: 110, height: 32)
        view.addSubview(activate)
        let deactivate = NSButton(title: "Deactivate", target: self, action: #selector(deactivateDriver))
        deactivate.bezelStyle = .rounded
        deactivate.frame = NSRect(x: 135, y: 24, width: 110, height: 32)
        view.addSubview(deactivate)
        window.contentView = view
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }
    @objc private func activateDriver() {
        let request = OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: "com.tarekwasfy.h200.driver", queue: .main)
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
        status.stringValue = "Activation requested."
    }
    @objc private func deactivateDriver() {
        let request = OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: "com.tarekwasfy.h200.driver", queue: .main)
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
        status.stringValue = "Deactivation requested."
    }
    func request(_ request: OSSystemExtensionRequest, actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction { .replace }
    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) { status.stringValue = "Approval required in System Settings." }
    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        status.stringValue = result == .willCompleteAfterReboot ? "A restart is required." : "Request completed."
    }
    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        status.stringValue = error.localizedDescription
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}
let app = NSApplication.shared
let delegate = AppDelegate()
app.setActivationPolicy(.regular)
app.delegate = delegate
app.run()
