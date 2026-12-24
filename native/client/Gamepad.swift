// SPDX-License-Identifier: MPL-2.0

enum GamepadKind: Hashable, Sendable {
    case generic, xbox, playStation, nintendo

    var native: ArcGamepadKind {
        switch self {
        case .generic: ARC_GAMEPAD_GENERIC
        case .xbox: ARC_GAMEPAD_XBOX
        case .playStation: ARC_GAMEPAD_PLAYSTATION
        case .nintendo: ARC_GAMEPAD_NINTENDO
        }
    }

    init(_ kind: ArcGamepadKind) {
        switch kind {
        case ARC_GAMEPAD_XBOX: self = .xbox
        case ARC_GAMEPAD_PLAYSTATION: self = .playStation
        case ARC_GAMEPAD_NINTENDO: self = .nintendo
        default: self = .generic
        }
    }
}

struct GamepadInfo: Hashable, Sendable {
    let index: UInt32
    let kind: GamepadKind
    let name: String
    let motion, touchpad, rumble, triggerRumble, light: Bool

    func connect(to session: OpaquePointer) -> Bool {
        name.withCString {
            arc_stream_gamepad_connected(session, ArcGamepadInfo(
                index: index, kind: kind.native, name: $0, motion: motion, touchpad: touchpad,
                rumble: rumble, trigger_rumble: triggerRumble, light: light))
        }
    }
}

struct GamepadMotion: Hashable, Sendable {
    let gyroX, gyroY, gyroZ: Float
    let accelX, accelY, accelZ: Float

    var native: ArcGamepadMotion {
        ArcGamepadMotion(gyro_x: gyroX, gyro_y: gyroY, gyro_z: gyroZ,
                         accel_x: accelX, accel_y: accelY, accel_z: accelZ)
    }
}

struct GamepadTouch: Hashable, Sendable {
    let finger: UInt8
    let x, y: UInt16
}

struct GamepadInput: Hashable, Sendable {
    let index, buttons: UInt32
    let leftX, leftY, rightX, rightY: Int16
    let leftTrigger, rightTrigger: UInt16
    let motion: GamepadMotion?
    let touches: [GamepadTouch]

    func send(to session: OpaquePointer) -> Bool {
        touches.map { ArcGamepadTouch(finger: $0.finger, x: $0.x, y: $0.y) }.withUnsafeBufferPointer {
            var sample = ArcGamepadInput(
                index: index, buttons: buttons, left_x: leftX, left_y: leftY, right_x: rightX, right_y: rightY,
                left_trigger: leftTrigger, right_trigger: rightTrigger, has_motion: motion != nil,
                motion: motion?.native ?? ArcGamepadMotion(), touches: $0.baseAddress, touch_count: $0.count)
            return arc_stream_gamepad_input(session, &sample)
        }
    }
}

struct GamepadFeedback: Hashable, Sendable {
    let index: UInt32
    let lowFrequency, highFrequency, leftTrigger, rightTrigger: UInt16
    let light: UInt32?

    init(_ value: ArcGamepadFeedback) {
        index = value.index
        lowFrequency = value.low_frequency
        highFrequency = value.high_frequency
        leftTrigger = value.left_trigger
        rightTrigger = value.right_trigger
        light = value.has_light ? value.light : nil
    }
}
