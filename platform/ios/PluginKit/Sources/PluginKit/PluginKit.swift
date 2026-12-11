#if os(iOS) && !targetEnvironment(macCatalyst)
import ExtensionFoundation
import Foundation
import Observation
import PluginKitBridge
import XPC

/// Publishes the identities that iOS has made available to the C++ PluginManager.
@available(iOS 26.0, *)
@MainActor
public enum IOSPluginHost {
    private static var observation: Task<Void, Never>?

    /// Start once from the host app, using the extension point declared by its Xcode target.
    public static func start(at point: AppExtensionPoint) {
        guard observation == nil else { return }
        hpk_ios_register_host_v1(submit)
        observation = Task {
            do {
                let monitor = try await AppExtensionPoint.Monitor(appExtensionPoint: point)
                for await identities in Observations({ monitor.identities }) {
                    HostBridge.shared.update(identities)
                }
            } catch {
                HostBridge.shared.update([])
                NSLog("PluginKit could not monitor App Extensions: %@", String(describing: error))
            }
        }
    }
}

/// Supplies the system extension's connection handler without starting a UIKit application.
@available(iOS 26.0, *)
@MainActor
public enum IOSPluginExtension {
    private static var configurationStatus: Int32?

    /// Run the C++ configuration function with paths in the extension's own container.
    public static func configuration(
        configure: (UnsafePointer<CChar>, UnsafePointer<CChar>, UnsafePointer<CChar>) -> Int32
    ) -> ConnectionHandler {
        let status = configurationStatus ?? configureBundle(configure)
        configurationStatus = status
        return ConnectionHandler(onSessionRequest: { request in
            guard status == 0 else { return request.reject(reason: "PluginKit extension configuration failed (\(status))") }
            let peer = ExtensionPeer()
            return request.accept(incomingMessageHandler: { (message: XPCDictionary) -> XPCDictionary? in
                peer.handle(message)
            }, cancellationHandler: { _ in peer.close() })
        })
    }

    private static func configureBundle(
        _ configure: (UnsafePointer<CChar>, UnsafePointer<CChar>, UnsafePointer<CChar>) -> Int32
    ) -> Int32 {
        let bundle = Bundle.main
        let data = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
        if let executable = bundle.executableURL, let data {
            return bundle.bundlePath.withCString { directory in
                executable.path.withCString { binary in
                    data.appendingPathComponent("PluginKit", isDirectory: true).path.withCString { storage in
                        configure(directory, binary, storage)
                    }
                }
            }
        }
        return -1
    }
}

private func complete(_ request: UInt64, _ error: String? = nil, status: Int32 = -1) {
    guard request != 0 else { return }
    if let error {
        error.withCString { hpk_ios_complete_v1(request, status, $0) }
    } else {
        hpk_ios_complete_v1(request, 0, nil)
    }
}

@available(iOS 26.0, *)
private func submit(_ request: UInt64, _ operation: UInt32, _ bundle: UnsafePointer<CChar>?,
                    _ session: UInt64, _ view: UInt64, _ stream: Int32, _ callbacks: Int32) {
    if operation == HPK_IOS_CLOSE.rawValue {
        HostBridge.shared.close(session)
        return
    }
    guard let bundle else { complete(request, "Missing iOS App Extension identity"); return }
    let raw = xpc_dictionary_create_empty()
    xpc_dictionary_set_uint64(raw, "version", 1)
    xpc_dictionary_set_uint64(raw, "operation", UInt64(operation))
    xpc_dictionary_set_uint64(raw, "session", session)
    xpc_dictionary_set_uint64(raw, "view", view)
    for (name, descriptor) in [("stream", stream), ("callbacks", callbacks)] where descriptor >= 0 {
        guard let boxed = xpc_fd_create(descriptor) else { complete(request, "Cannot retain socket for XPC"); return }
        xpc_dictionary_set_value(raw, name, boxed)
    }
    let message = XPCDictionary(raw)
    if operation == HPK_IOS_OPEN.rawValue || operation == HPK_IOS_DESCRIBE.rawValue {
        HostBridge.shared.open(String(cString: bundle), session, request, message)
    } else {
        HostBridge.shared.send(session, request, message)
    }
}

@available(iOS 26.0, *)
private final class HostBridge: @unchecked Sendable {
    static let shared = HostBridge()

    private struct Connection {
        let identity: AppExtensionIdentity
        let process: AppExtensionProcess
        let xpc: XPCSession

        func invalidate() {
            xpc.cancel(reason: "PluginKit session closed")
            process.invalidate()
        }
    }

    private struct Candidate: Encodable {
        let id: String
        let name: String
    }

    private let lock = NSLock()
    private var available: [String: AppExtensionIdentity] = [:]
    private var opening: [UInt64: AppExtensionIdentity] = [:]
    private var connections: [UInt64: Connection] = [:]

    func update(_ identities: [AppExtensionIdentity]) {
        let candidates = Dictionary(identities.map { ($0.bundleIdentifier, $0) }, uniquingKeysWith: { first, _ in first })
        let dropped = lock.withLock {
            available = candidates
            return connections.filter { candidates[$0.value.identity.bundleIdentifier] != $0.value.identity }.map(\.key)
        }
        let display = candidates.values.sorted { $0.bundleIdentifier < $1.bundleIdentifier }.map {
            Candidate(id: $0.bundleIdentifier, name: $0.localizedName)
        }
        if let json = try? JSONEncoder().encode(display) {
            String(decoding: json, as: UTF8.self).withCString { hpk_ios_publish_candidates_v1($0) }
        }
        for session in dropped { interrupted(session) }
    }

    func open(_ bundle: String, _ session: UInt64, _ request: UInt64, _ message: XPCDictionary) {
        guard let identity = lock.withLock({ () -> AppExtensionIdentity? in
            guard let identity = available[bundle], opening[session] == nil, connections[session] == nil else { return nil }
            opening[session] = identity
            return identity
        }) else {
            complete(request, "The iOS App Extension is no longer available")
            return
        }
        Task.detached {
            do {
                let process = try await AppExtensionProcess(configuration: .init(appExtensionIdentity: identity) {
                    self.interrupted(session)
                })
                let xpc: XPCSession
                do {
                    xpc = try process.makeXPCSession()
                    xpc.setCancellationHandler { _ in self.interrupted(session) }
                    try xpc.activate()
                } catch {
                    process.invalidate()
                    throw error
                }
                let connection = Connection(identity: identity, process: process, xpc: xpc)
                let admitted = self.lock.withLock {
                    guard self.opening.removeValue(forKey: session) != nil,
                          self.available[bundle] == identity else { return false }
                    self.connections[session] = connection
                    return true
                }
                guard admitted else {
                    connection.invalidate()
                    complete(request, "The iOS App Extension session was closed while connecting")
                    return
                }
                self.send(session, request, message)
            } catch {
                self.close(session)
                complete(request, String(describing: error))
            }
        }
    }

    func send(_ session: UInt64, _ request: UInt64, _ message: XPCDictionary) {
        guard let connection = lock.withLock({ connections[session] }) else {
            complete(request, "The iOS App Extension session is closed")
            return
        }
        connection.xpc.send(message: message) { result in
            switch result {
            case .success(let response):
                guard let status: Int32 = response["status"] else {
                    complete(request, "Invalid iOS App Extension XPC reply")
                    return
                }
                complete(request, status == 0 ? nil : "The iOS App Extension rejected the request (\(status))", status: status)
            case .failure(let error):
                complete(request, String(describing: error))
                self.interrupted(session)
            }
        }
    }

    func close(_ session: UInt64) {
        let connection = lock.withLock {
            opening.removeValue(forKey: session)
            return connections.removeValue(forKey: session)
        }
        connection?.invalidate()
    }

    private func interrupted(_ session: UInt64) {
        hpk_ios_interrupted_v1(session)
        close(session)
    }
}

@available(iOS 26.0, *)
private final class ExtensionPeer: @unchecked Sendable {
    private let lock = NSLock()
    private var session: UInt64?

    func handle(_ message: XPCDictionary) -> XPCDictionary {
        let reply = xpc_dictionary_create_empty()
        let status = message.withUnsafeUnderlyingDictionary { raw -> Int32 in
            let id = xpc_dictionary_get_uint64(raw, "session")
            let view = xpc_dictionary_get_uint64(raw, "view")
            guard xpc_dictionary_get_uint64(raw, "version") == 1,
                  let operation = UInt32(exactly: xpc_dictionary_get_uint64(raw, "operation")), id != 0 else { return -1 }
            return lock.withLock {
                if operation == HPK_IOS_OPEN.rawValue {
                    guard session == nil else { return -1 }
                } else if operation != HPK_IOS_DESCRIBE.rawValue {
                    guard session == id else { return -1 }
                }
                let status = hpk_ios_extension_request_v1(operation, id, view,
                    xpc_dictionary_dup_fd(raw, "stream"), xpc_dictionary_dup_fd(raw, "callbacks"))
                if status == 0 && operation == HPK_IOS_OPEN.rawValue { session = id }
                return status
            }
        }
        xpc_dictionary_set_int64(reply, "status", Int64(status))
        return XPCDictionary(reply)
    }

    func close() {
        lock.withLock {
            guard let id = session else { return }
            session = nil
            _ = hpk_ios_extension_request_v1(HPK_IOS_CLOSE.rawValue, id, 0, -1, -1)
        }
    }
}
#endif
