// SPDX-License-Identifier: MPL-2.0

import AppKit
import CoreHaptics
import GameController
import OSLog

/// Bits of `GamepadInput.buttons` in the order of design document 11.
private enum GamepadButton {
    static let south: UInt32 = 1 << 0
    static let east: UInt32 = 1 << 1
    static let west: UInt32 = 1 << 2
    static let north: UInt32 = 1 << 3
    static let back: UInt32 = 1 << 4
    static let guide: UInt32 = 1 << 5
    static let start: UInt32 = 1 << 6
    static let leftStick: UInt32 = 1 << 7
    static let rightStick: UInt32 = 1 << 8
    static let leftShoulder: UInt32 = 1 << 9
    static let rightShoulder: UInt32 = 1 << 10
    static let dpadUp: UInt32 = 1 << 11
    static let dpadDown: UInt32 = 1 << 12
    static let dpadLeft: UInt32 = 1 << 13
    static let dpadRight: UInt32 = 1 << 14
    static let misc1: UInt32 = 1 << 15
    static let rightPaddle1: UInt32 = 1 << 16
    static let leftPaddle1: UInt32 = 1 << 17
    static let rightPaddle2: UInt32 = 1 << 18
    static let leftPaddle2: UInt32 = 1 << 19
    static let touchpad: UInt32 = 1 << 20
}

protocol GameControllerSession: AnyObject {
    func gamepadConnected(info: GamepadInfo)
    func gamepadDisconnected(index: UInt32)
    func sendGamepad(input: GamepadInput)
}

@MainActor
protocol GameControllerTarget: AnyObject {
    var gameControllerSession: (any GameControllerSession)? { get }
}

/// Passes the Mac's game controllers to the session window the user worked
/// in last, design document 11, and plays the host's rumble and light on
/// them. Controllers keep their index from 0 to 3 while they stay
/// connected. The GameController framework delivers input only while the
/// app is active, so leaving the app sends every controller at rest.
@MainActor
final class GameControllers: NSObject {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "game-controllers")
    private static let maxControllers: UInt32 = 4

    private var pads: [GameControllerPad] = []
    /// The session that has the controllers.
    private var session: (any GameControllerSession)?
    /// The session window whose session gets the controllers.
    weak var target: (any GameControllerTarget)? {
        didSet { update() }
    }

    override init() {
        super.init()
        let center = NotificationCenter.default
        center.addObserver(self, selector: #selector(controllerDidConnect), name: .GCControllerDidConnect, object: nil)
        center.addObserver(self, selector: #selector(controllerDidDisconnect), name: .GCControllerDidDisconnect, object: nil)
        center.addObserver(self, selector: #selector(appDidResignActive), name: NSApplication.didResignActiveNotification, object: nil)
        center.addObserver(self, selector: #selector(appDidBecomeActive), name: NSApplication.didBecomeActiveNotification, object: nil)
        for controller in GCController.controllers() {
            add(controller)
        }
    }

    /// Moves the controllers to the target's session, or keeps them on the
    /// Mac while the target has none or its computer's settings keep them.
    func update() {
        let next = target?.gameControllerSession
        guard next !== session else { return }
        if let session {
            for pad in pads {
                session.gamepadDisconnected(index: pad.index)
                pad.rumble?.stop()
            }
        }
        session = next
        for pad in pads {
            pad.passesToHost(next != nil)
            next?.gamepadConnected(info: pad.info)
            next?.sendGamepad(input: pad.input(atRest: !NSApp.isActive))
        }
    }

    /// Plays a game's rumble and light on the controller, when it comes
    /// from the session that has the controllers.
    func apply(_ feedback: GamepadFeedback, from feedbackSession: any GameControllerSession) {
        guard feedbackSession === session, let pad = pads.first(where: { $0.index == feedback.index }) else { return }
        pad.rumble?.apply(feedback)
        if let light = feedback.light {
            pad.controller.light?.color = GCColor(
                red: Float((light >> 16) & 0xFF) / 255,
                green: Float((light >> 8) & 0xFF) / 255,
                blue: Float(light & 0xFF) / 255
            )
        }
    }

    @objc private func controllerDidConnect(_ notification: Notification) {
        add(notification.object as! GCController)
    }

    @objc private func controllerDidDisconnect(_ notification: Notification) {
        let controller = notification.object as! GCController
        guard let position = pads.firstIndex(where: { $0.controller === controller }) else { return }
        let pad = pads.remove(at: position)
        pad.rumble?.stop()
        session?.gamepadDisconnected(index: pad.index)
        Self.logger.notice("Controller \(pad.index) disconnected")
    }

    @objc private func appDidResignActive(_ notification: Notification) {
        for pad in pads {
            session?.sendGamepad(input: pad.input(atRest: true))
        }
    }

    @objc private func appDidBecomeActive(_ notification: Notification) {
        for pad in pads {
            session?.sendGamepad(input: pad.input(atRest: false))
        }
    }

    /// Takes a controller with a full gamepad layout under the lowest free index.
    private func add(_ controller: GCController) {
        guard controller.extendedGamepad != nil, !pads.contains(where: { $0.controller === controller }) else { return }
        let taken = Set(pads.map(\.index))
        guard let index = (0..<Self.maxControllers).first(where: { !taken.contains($0) }) else {
            Self.logger.notice("A fifth controller stays on the Mac")
            return
        }
        let pad = GameControllerPad(index: index, controller: controller) { [weak self] pad in
            guard NSApp.isActive else { return }
            self?.session?.sendGamepad(input: pad.input(atRest: false))
        }
        pads.append(pad)
        Self.logger.notice("Controller \(index) connected: \(pad.info.name, privacy: .public)")
        if let session {
            pad.passesToHost(true)
            session.gamepadConnected(info: pad.info)
            session.sendGamepad(input: pad.input(atRest: !NSApp.isActive))
        }
    }
}

/// One controller with its index, what it offers the host, and its motors.
@MainActor
private final class GameControllerPad {
    /// Standard gravity, for accelerations the framework reports in g.
    private static let gravity = 9.80665

    let index: UInt32
    let controller: GCController
    let info: GamepadInfo
    let rumble: ControllerRumble?

    init(index: UInt32, controller: GCController, onChange: @escaping @MainActor (GameControllerPad) -> Void) {
        self.index = index
        self.controller = controller
        let gamepad = controller.extendedGamepad!
        let haptics = controller.haptics
        info = GamepadInfo(
            index: index,
            kind: Self.kind(of: controller),
            name: controller.vendorName ?? controller.productCategory,
            motion: controller.motion?.hasRotationRate == true,
            touchpad: false,
            rumble: haptics != nil,
            triggerRumble: haptics?.supportedLocalities.contains(.leftTrigger) == true,
            light: controller.light != nil
        )
        rumble = haptics.map(ControllerRumble.init)
        gamepad.valueChangedHandler = { [weak self] _, _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                onChange(self)
            }
        }
        if info.motion {
            controller.motion?.valueChangedHandler = { [weak self] _ in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    onChange(self)
                }
            }
        }
    }

    /// While a session has the controller, buttons that macOS keeps for
    /// itself, such as the Home button, go to the host, and the motion
    /// sensors run.
    func passesToHost(_ passes: Bool) {
        for element in controller.physicalInputProfile.allElements where element.isBoundToSystemGesture {
            element.preferredSystemGestureState = passes ? .disabled : .enabled
        }
        if info.motion, controller.motion?.sensorsRequireManualActivation == true {
            controller.motion?.sensorsActive = passes
        }
    }

    /// The controller's state, or no buttons held and the sticks centered.
    func input(atRest: Bool) -> GamepadInput {
        guard !atRest else {
            return GamepadInput(
                index: index, buttons: 0, leftX: 0, leftY: 0, rightX: 0, rightY: 0,
                leftTrigger: 0, rightTrigger: 0, motion: nil, touches: []
            )
        }
        let gamepad = controller.extendedGamepad!
        return GamepadInput(
            index: index,
            buttons: buttons(of: gamepad),
            leftX: axis(gamepad.leftThumbstick.xAxis),
            leftY: axis(gamepad.leftThumbstick.yAxis),
            rightX: axis(gamepad.rightThumbstick.xAxis),
            rightY: axis(gamepad.rightThumbstick.yAxis),
            leftTrigger: trigger(gamepad.leftTrigger),
            rightTrigger: trigger(gamepad.rightTrigger),
            motion: info.motion ? controller.motion.map(motion) : nil,
            touches: []
        )
    }

    private func buttons(of gamepad: GCExtendedGamepad) -> UInt32 {
        var buttons: [(GCControllerButtonInput?, UInt32)] = [
            (gamepad.buttonA, GamepadButton.south),
            (gamepad.buttonB, GamepadButton.east),
            (gamepad.buttonX, GamepadButton.west),
            (gamepad.buttonY, GamepadButton.north),
            (gamepad.buttonOptions, GamepadButton.back),
            (gamepad.buttonHome, GamepadButton.guide),
            (gamepad.buttonMenu, GamepadButton.start),
            (gamepad.leftThumbstickButton, GamepadButton.leftStick),
            (gamepad.rightThumbstickButton, GamepadButton.rightStick),
            (gamepad.leftShoulder, GamepadButton.leftShoulder),
            (gamepad.rightShoulder, GamepadButton.rightShoulder),
            (gamepad.dpad.up, GamepadButton.dpadUp),
            (gamepad.dpad.down, GamepadButton.dpadDown),
            (gamepad.dpad.left, GamepadButton.dpadLeft),
            (gamepad.dpad.right, GamepadButton.dpadRight),
        ]
        switch gamepad {
        case let xbox as GCXboxGamepad:
            buttons += [
                (xbox.buttonShare, GamepadButton.misc1),
                (xbox.paddleButton1, GamepadButton.rightPaddle1),
                (xbox.paddleButton2, GamepadButton.rightPaddle2),
                (xbox.paddleButton3, GamepadButton.leftPaddle1),
                (xbox.paddleButton4, GamepadButton.leftPaddle2),
            ]
        case let dualSense as GCDualSenseGamepad:
            buttons.append((dualSense.touchpadButton, GamepadButton.touchpad))
        case let dualShock as GCDualShockGamepad:
            buttons.append((dualShock.touchpadButton, GamepadButton.touchpad))
        default:
            break
        }
        return buttons.reduce(0) { bits, entry in
            entry.0?.isPressed == true ? bits | entry.1 : bits
        }
    }

    private func axis(_ input: GCControllerAxisInput) -> Int16 {
        Int16(clamping: Int((input.value * 32767).rounded()))
    }

    private func trigger(_ input: GCControllerButtonInput) -> UInt16 {
        UInt16((min(max(input.value, 0), 1) * 65535).rounded())
    }

    private func motion(_ motion: GCMotion) -> GamepadMotion {
        let rate = motion.rotationRate
        let acceleration = motion.hasGravityAndUserAcceleration
            ? GCAcceleration(
                x: motion.gravity.x + motion.userAcceleration.x,
                y: motion.gravity.y + motion.userAcceleration.y,
                z: motion.gravity.z + motion.userAcceleration.z
            )
            : motion.acceleration
        return GamepadMotion(
            gyroX: Float(rate.x),
            gyroY: Float(rate.y),
            gyroZ: Float(rate.z),
            accelX: Float(acceleration.x * Self.gravity),
            accelY: Float(acceleration.y * Self.gravity),
            accelZ: Float(acceleration.z * Self.gravity)
        )
    }

    private static func kind(of controller: GCController) -> GamepadKind {
        switch controller.extendedGamepad {
        case is GCXboxGamepad:
            return .xbox
        case is GCDualSenseGamepad, is GCDualShockGamepad:
            return .playStation
        default:
            let category = controller.productCategory
            let nintendo = category.localizedCaseInsensitiveContains("Switch")
                || category.localizedCaseInsensitiveContains("Joy-Con")
            return nintendo ? .nintendo : .generic
        }
    }
}

extension GamepadKind {
    /// The controller as the user knows it, with its article.
    var title: String {
        switch self {
        case .xbox: "an Xbox controller"
        case .playStation: "a PlayStation controller"
        case .nintendo: "a Nintendo controller"
        case .generic: "a game controller"
        }
    }
}

/// Plays the host's rumble on a controller's motors through Core Haptics.
/// Controllers without separate grip motors play the stronger of the two.
@MainActor
private final class ControllerRumble {
    private let leftGrip: HapticMotor?
    private let rightGrip: HapticMotor?
    private let grips: HapticMotor?
    private let leftTrigger: HapticMotor?
    private let rightTrigger: HapticMotor?

    init(haptics: GCDeviceHaptics) {
        let localities = haptics.supportedLocalities
        let separateGrips = localities.contains(.leftHandle) && localities.contains(.rightHandle)
        leftGrip = separateGrips ? HapticMotor(haptics: haptics, locality: .leftHandle) : nil
        rightGrip = separateGrips ? HapticMotor(haptics: haptics, locality: .rightHandle) : nil
        grips = separateGrips ? nil : HapticMotor(haptics: haptics, locality: .default)
        leftTrigger = localities.contains(.leftTrigger) ? HapticMotor(haptics: haptics, locality: .leftTrigger) : nil
        rightTrigger = localities.contains(.rightTrigger) ? HapticMotor(haptics: haptics, locality: .rightTrigger) : nil
    }

    func apply(_ feedback: GamepadFeedback) {
        let low = Self.strength(feedback.lowFrequency)
        let high = Self.strength(feedback.highFrequency)
        leftGrip?.play(low)
        rightGrip?.play(high)
        grips?.play(max(low, high))
        leftTrigger?.play(Self.strength(feedback.leftTrigger))
        rightTrigger?.play(Self.strength(feedback.rightTrigger))
    }

    func stop() {
        for motor in [leftGrip, rightGrip, grips, leftTrigger, rightTrigger] {
            motor?.play(0)
        }
    }

    private static func strength(_ value: UInt16) -> Float {
        Float(value) / Float(UInt16.max)
    }
}

/// One motor that runs a looping continuous haptic event, whose strength
/// follows the host through the intensity control.
@MainActor
private final class HapticMotor {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "game-controllers")
    /// Length of the looped event.
    private static let eventSeconds: TimeInterval = 30

    private let engine: CHHapticEngine
    private var player: CHHapticAdvancedPatternPlayer?
    private var strength: Float = 0

    init?(haptics: GCDeviceHaptics, locality: GCHapticsLocality) {
        guard let engine = haptics.createEngine(withLocality: locality) else {
            Self.logger.error("No haptic engine for \(locality.rawValue, privacy: .public)")
            return nil
        }
        self.engine = engine
        // A stopped or reset engine loses its players. The host repeats the
        // rumble every 100 ms while a motor runs, so its next strength
        // starts the engine again at that pace.
        engine.stoppedHandler = { [weak self] _ in
            Task { @MainActor in self?.engineStopped() }
        }
        engine.resetHandler = { [weak self] in
            Task { @MainActor in self?.engineStopped() }
        }
    }

    func play(_ next: Float) {
        guard next != strength else { return }
        let starting = strength == 0
        strength = next
        do {
            guard next > 0 else {
                try player?.stop(atTime: CHHapticTimeImmediate)
                return
            }
            let player = try self.player ?? makePlayer()
            let control = CHHapticDynamicParameter(parameterID: .hapticIntensityControl, value: next, relativeTime: 0)
            try player.sendParameters([control], atTime: CHHapticTimeImmediate)
            if starting {
                try player.start(atTime: CHHapticTimeImmediate)
            }
        } catch {
            Self.logger.error("Rumble failed: \(error.localizedDescription, privacy: .public)")
        }
    }

    private func makePlayer() throws -> CHHapticAdvancedPatternPlayer {
        try engine.start()
        let event = CHHapticEvent(
            eventType: .hapticContinuous,
            parameters: [
                CHHapticEventParameter(parameterID: .hapticIntensity, value: 1),
                CHHapticEventParameter(parameterID: .hapticSharpness, value: 0.5),
            ],
            relativeTime: 0,
            duration: Self.eventSeconds
        )
        let player = try engine.makeAdvancedPlayer(with: CHHapticPattern(events: [event], parameters: []))
        player.loopEnabled = true
        self.player = player
        return player
    }

    private func engineStopped() {
        player = nil
        strength = 0
    }
}
