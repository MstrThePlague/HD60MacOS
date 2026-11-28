// SPDX-License-Identifier: GPL-2.0-only
// HD60 Probe installer: activates or deactivates the embedded driver extension.
//
//   open /Applications/HD60Probe.app                      -> activate
//   /Applications/HD60Probe.app/Contents/MacOS/HD60Probe deactivate

import Foundation
import SystemExtensions

let driverID = "io.github.mstrtheplague.HD60Probe.Driver"

final class Delegate: NSObject, OSSystemExtensionRequestDelegate {
    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        print("Replacing \(existing.bundleShortVersion) with \(ext.bundleShortVersion)")
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        print("Needs approval: System Settings > General > Login Items & Extensions > Driver Extensions")
    }

    func request(_ request: OSSystemExtensionRequest,
                 didFinishWithResult result: OSSystemExtensionRequest.Result) {
        print(result == .completed ? "Done." : "Done; reboot required.")
        exit(0)
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        print("Failed: \(error.localizedDescription) (\((error as NSError).code))")
        exit(1)
    }
}

let delegate = Delegate()
let deactivate = CommandLine.arguments.contains("deactivate")
let request = deactivate
    ? OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: driverID, queue: .main)
    : OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: driverID, queue: .main)
request.delegate = delegate
print(deactivate ? "Deactivating \(driverID)…" : "Activating \(driverID)…")
OSSystemExtensionManager.shared.submitRequest(request)
dispatchMain()
