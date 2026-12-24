// SPDX-License-Identifier: MPL-2.0

import Foundation
import SystemConfiguration

/// The proxy that this Mac's network settings choose for a URL: a fixed
/// HTTPS proxy, or the result of automatic proxy configuration by a PAC file
/// or WPAD.
@MainActor
enum SystemProxy {
    /// One choice of the settings or of a PAC script, in their order.
    private enum Choice: Sendable {
        case direct
        /// An HTTP proxy as "http://host:port".
        case http(String)
        /// A PAC file to run for the URL.
        case script(URL)
        /// The JavaScript of a PAC file to run for the URL.
        case javaScript(String)
        /// A proxy that DesktopArc cannot use, such as SOCKS.
        case unusable
    }

    /// The HTTP proxy for `url`, or nil for a direct connection. Proxies
    /// that DesktopArc cannot use are skipped in favor of the next choice.
    static func resolve(for url: URL) async -> String? {
        await resolve(for: url, settings: CFNetworkCopySystemProxySettings()!.takeRetainedValue())
    }

    /// Resolve against one snapshot, including any PAC script in that snapshot.
    static func resolve(for url: URL, settings: CFDictionary) async -> String? {
        let choices = Self.choices(CFNetworkCopyProxiesForURL(url as CFURL, settings).takeRetainedValue())
        return await resolve(choices, for: url)
    }

    private static func resolve(_ choices: [Choice], for url: URL) async -> String? {
        for choice in choices {
            switch choice {
            case .direct:
                return nil
            case .http(let proxy):
                return proxy
            case .script(let script):
                return await resolve(runScript { CFNetworkExecuteProxyAutoConfigurationURL(script as CFURL, url as CFURL, $0, $1) }, for: url)
            case .javaScript(let script):
                return await resolve(runScript { CFNetworkExecuteProxyAutoConfigurationScript(script as CFString, url as CFURL, $0, $1) }, for: url)
            case .unusable:
                continue
            }
        }
        return nil
    }

    private nonisolated static func choices(_ proxies: CFArray) -> [Choice] {
        (proxies as! [[String: Any]]).map { proxy in
            switch proxy[kCFProxyTypeKey as String] as! CFString {
            case kCFProxyTypeNone:
                return .direct
            case kCFProxyTypeHTTP, kCFProxyTypeHTTPS:
                guard let host = proxy[kCFProxyHostNameKey as String] as? String,
                      let port = proxy[kCFProxyPortNumberKey as String] as? Int
                else {
                    return .unusable
                }
                return .http("http://\(host):\(port)")
            case kCFProxyTypeAutoConfigurationURL:
                return .script(proxy[kCFProxyAutoConfigurationURLKey as String] as! URL)
            case kCFProxyTypeAutoConfigurationJavaScript:
                return .javaScript(proxy[kCFProxyAutoConfigurationJavaScriptKey as String] as! String)
            default:
                return .unusable
            }
        }
    }

    /// A PAC script that runs on the main run loop until it calls back.
    private final class RunningScript {
        let continuation: CheckedContinuation<[Choice], Never>
        var source: CFRunLoopSource?

        init(continuation: CheckedContinuation<[Choice], Never>) {
            self.continuation = continuation
        }
    }

    /// Runs a PAC script that `start` hands to CFNetwork. A script that
    /// fails to load or run leaves the connection direct, as browsers do.
    private static func runScript(
        _ start: (CFProxyAutoConfigurationResultCallback, UnsafeMutablePointer<CFStreamClientContext>) -> CFRunLoopSource
    ) async -> [Choice] {
        await withCheckedContinuation { continuation in
            let running = RunningScript(continuation: continuation)
            var context = CFStreamClientContext(version: 0, info: Unmanaged.passRetained(running).toOpaque(), retain: nil, release: nil, copyDescription: nil)
            let source = start({ info, proxies, error in
                let running = Unmanaged<RunningScript>.fromOpaque(info).takeRetainedValue()
                CFRunLoopSourceInvalidate(running.source)
                running.continuation.resume(returning: error == nil ? SystemProxy.choices(proxies) : [.direct])
            }, &context)
            running.source = source
            CFRunLoopAddSource(CFRunLoopGetMain(), source, .commonModes)
        }
    }

    private final class Watcher {
        let changed: @MainActor () -> Void

        init(changed: @escaping @MainActor () -> Void) {
            self.changed = changed
        }
    }

    /// Calls `changed` on the main thread whenever the proxy settings of the
    /// network that this Mac uses change, for example after a network
    /// switch, for the rest of the app's life.
    static func watchChanges(_ changed: @escaping @MainActor () -> Void) {
        let watcher = Unmanaged.passRetained(Watcher(changed: changed)).toOpaque()
        var context = SCDynamicStoreContext(version: 0, info: watcher, retain: nil, release: nil, copyDescription: nil)
        let store = SCDynamicStoreCreate(nil, "DesktopArc" as CFString, { _, _, info in
            let watcher = Unmanaged<Watcher>.fromOpaque(info!).takeUnretainedValue()
            MainActor.assumeIsolated { watcher.changed() }
        }, &context)!
        SCDynamicStoreSetNotificationKeys(store, [SCDynamicStoreKeyCreateProxies(nil)] as CFArray, nil)
        CFRunLoopAddSource(CFRunLoopGetMain(), SCDynamicStoreCreateRunLoopSource(nil, store, 0)!, .commonModes)
    }
}
