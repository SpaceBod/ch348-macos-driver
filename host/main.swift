import Foundation
import SystemExtensions

guard let driverIdentifier = Bundle.main.object(forInfoDictionaryKey: "DriverIdentifier") as? String else {
    fatalError("Info.plist has no DriverIdentifier")
}

func restartRunningDriver() -> Int32 {
    let ports = (try? FileManager.default.contentsOfDirectory(atPath: "/dev")) ?? []
    guard let port = ports.first(where: { name in ["CH348", "CH344", "CH9344"].contains { name.hasPrefix("cu.usbserial-\($0)-") } }) else { return 0 }
    let descriptor = open("/dev/" + port, O_RDWR | O_NOCTTY | O_NONBLOCK)
    guard descriptor >= 0 else { return errno }
    defer { close(descriptor) }
    let setLatency: UInt = 0x8008_5400
    var restart: UInt = 0xffff_ffff
    return ioctl(descriptor, setLatency, &restart) == 0 ? 0 : errno
}

final class ExtensionRequest: NSObject, OSSystemExtensionRequestDelegate {
    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension replacement: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        print("Replacing build \(existing.bundleVersion) with build \(replacement.bundleVersion)")
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        print("Approve the driver in System Settings > General > Login Items & Extensions > Driver Extensions")
    }

    func request(_ request: OSSystemExtensionRequest,
                 didFinishWithResult result: OSSystemExtensionRequest.Result) {
        print(result == .completed ? "Done" : "Restart the Mac to finish")
        exit(0)
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let failure = error as NSError
        print("Failed: \(failure.domain) \(failure.code) \(failure.localizedDescription)")
        exit(1)
    }
}

setvbuf(stdout, nil, _IOLBF, 0)
if CommandLine.arguments.dropFirst().first == "restart" {
    let result = restartRunningDriver()
    print(result == 0 ? "Restarted" : "Restart failed: \(String(cString: strerror(result)))")
    exit(result == 0 ? 0 : 1)
}
let delegate = ExtensionRequest()
let request: OSSystemExtensionRequest
switch CommandLine.arguments.dropFirst().first ?? "activate" {
case "activate":
    request = .activationRequest(forExtensionWithIdentifier: driverIdentifier, queue: .main)
case "deactivate":
    request = .deactivationRequest(forExtensionWithIdentifier: driverIdentifier, queue: .main)
default:
    print("Usage: CH34X [activate|deactivate|restart]")
    exit(2)
}
request.delegate = delegate
OSSystemExtensionManager.shared.submitRequest(request)
dispatchMain()
