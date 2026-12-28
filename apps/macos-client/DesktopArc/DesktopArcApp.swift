// SPDX-License-Identifier: MPL-2.0

import SwiftUI

@main
struct DesktopArcApp: App {
    @NSApplicationDelegateAdaptor private var appDelegate: AppDelegate

    var body: some Scene {
        Window("DesktopArc", id: "computers") {
            ComputerListView(
                computers: appDelegate.computers,
                nearby: appDelegate.nearby,
                account: appDelegate.account,
                windows: appDelegate.windows,
                state: appDelegate.computerList
            )
        }
        .commands {
            ToolbarCommands()
            CommandGroup(after: .appInfo) {
                if appDelegate.updates.updater != nil {
                    Button("Check for Updates…") { appDelegate.updates.checkForUpdates() }
                        .disabled(!appDelegate.updates.canCheckForUpdates)
                }
            }
            CommandGroup(after: .newItem) {
                ConnectToAddressCommand(state: appDelegate.computerList)
                Menu("Open Recent") {
                    ForEach(appDelegate.computers.recentComputers) { computer in
                        Button(computer.name) { appDelegate.windows.connect(to: computer, isSaved: true) }
                    }
                }
                .disabled(appDelegate.computers.recentComputers.isEmpty)
                Button("Play Stream Capture…") { appDelegate.windows.openStreamCapture() }
                    .keyboardShortcut("o")
            }
            CommandGroup(after: .importExport) {
                Button("Import Computers…") { appDelegate.computers.importFromFile() }
                ImportFromURLCommand(state: appDelegate.computerList)
                Button("Export Computers…") { appDelegate.computers.exportToFile() }
                    .disabled(appDelegate.computers.computers.isEmpty)
            }
            SessionCommands(windows: appDelegate.windows)
            CommandGroup(before: .windowList) {
                Button("File Transfers") { appDelegate.windows.showFileTransfers(makingKey: true) }
                    .keyboardShortcut("l", modifiers: [.control, .option, .command])
                Divider()
            }
            CommandGroup(after: .help) {
                Button("Save Diagnostic Log…") { Diagnostics.saveLog() }
            }
        }
        Settings {
            SettingsView(
                computers: appDelegate.computers,
                sync: appDelegate.sync,
                account: appDelegate.account,
                updates: appDelegate.updates
            )
        }
    }
}

/// Owns the app's models, because the Dock menu needs them outside of any scene.
@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    /// The Dock menu lists this many recent computers.
    private static let dockMenuLimit = 8

    let computers: ComputerStore
    let sync: ComputerSync
    let nearby = NearbyComputers()
    let account = AccountModel()
    let fileTransfers = FileTransferList()
    let windows: SessionWindows
    let updates: AppUpdates
    let computerList = ComputerListState()

    override init() {
        arc_client_start_logging()
        AppSettings.registerDefaults()
        CrashReports.shared.start()
        HostClipboard.removeCachedFiles()
        computers = ComputerStore()
        sync = ComputerSync(store: computers)
        windows = SessionWindows(computers: computers, nearby: nearby, account: account, fileTransfers: fileTransfers)
        updates = AppUpdates(windows: windows)
        super.init()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        account.start()
    }

    func applicationWillTerminate(_ notification: Notification) {
        windows.endSessions()
    }

    func applicationDockMenu(_ sender: NSApplication) -> NSMenu? {
        let menu = NSMenu()
        for computer in computers.recentComputers.prefix(Self.dockMenuLimit) {
            let item = NSMenuItem(title: computer.name, action: #selector(connectFromDockMenu), keyEquivalent: "")
            item.target = self
            item.representedObject = computer.id
            menu.addItem(item)
        }
        return menu
    }

    @objc private func connectFromDockMenu(_ sender: NSMenuItem) {
        let id = sender.representedObject as! UUID
        if let computer = computers.computers.first(where: { $0.id == id }) {
            windows.connect(to: computer, isSaved: true)
        }
    }

    /// Links such as desktoparc://studio-pc.local connect to their address.
    func application(_ application: NSApplication, open urls: [URL]) {
        for address in urls.compactMap(HostAddress.init(url:)) {
            windows.connect(to: address)
        }
    }

    /// A saved computer chosen in Spotlight connects.
    func application(
        _ application: NSApplication,
        continue userActivity: NSUserActivity,
        restorationHandler: @escaping ([any NSUserActivityRestoring]) -> Void
    ) -> Bool {
        guard let id = ComputerSpotlight.computerID(in: userActivity),
              let computer = computers.computers.first(where: { $0.id == id })
        else {
            return false
        }
        windows.connect(to: computer, isSaved: true)
        return true
    }
}

/// Opens the computer list with the Connect to Address sheet.
private struct ConnectToAddressCommand: View {
    let state: ComputerListState
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        Button("Connect to Address…") {
            openWindow(id: "computers")
            state.isConnectingToAddress = true
        }
        .keyboardShortcut("k")
    }
}

/// Opens the computer list with the Import from URL sheet.
private struct ImportFromURLCommand: View {
    let state: ComputerListState
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        Button("Import Computers from URL…") {
            openWindow(id: "computers")
            state.isImportingFromURL = true
        }
    }
}
