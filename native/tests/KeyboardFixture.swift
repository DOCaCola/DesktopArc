// SPDX-License-Identifier: MPL-2.0
import Foundation

enum KeyboardFixture {
    @MainActor
    static func check() throws {
        precondition(MacKeyboard.usage(forKeyCode: 0) == 4)
        precondition(macKeyUsage(keyCode: 0x0a, isoKeyboard: false) == 0x64)
        precondition(macKeyUsage(keyCode: 0x0a, isoKeyboard: true) == 0x35)
        precondition(macKeyUsage(keyCode: 0xff, isoKeyboard: false) == nil)
        precondition(keyName(usage: 0xe3, platform: .mac) == "Left Command")
        precondition(keyName(usage: 0xe3, platform: .windows) == "Left Win")
        precondition(keyName(usage: 0xffff, platform: .windows) == nil)
        precondition(remapTargetKeys().contains(0xe3))
        precondition(!defaultKeyboardProfile(host: .mac).shortcutConversions)
        precondition(defaultKeyboardProfile(host: .windows).shortcutConversions)
        let system = sendKeysMenu(host: .windows)[0]
        precondition(system.title == "System" && system.entries[0].action == .secureAttention)
        precondition(system.entries.contains { $0.action == .keys(usages: [0xe0, 0xe1, 0x29]) })
        precondition(sendKeysMenu(host: .mac)[0].entries[0].action == .keys(usages: [0xe3, 0xe2, 0x29]))

        let settings = KeyboardSettings(mappings: [KeyMapping(from: 7, to: [0xe0, 6]), KeyMapping(from: 8, to: [])])
        let data = try JSONEncoder().encode(settings)
        let saved = try JSONDecoder().decode(KeyboardSettings.self, from: data)
        precondition(settings == saved)
        let profile = saved.profile(host: .windows)
        precondition(profile.layout == .mac && profile.shortcutConversions && profile.delaysModifiers)
        precondition(profile.remaps == [KeyRemap(from: 7, to: [0xe0, 6]), KeyRemap(from: 8, to: [])])
        let session = try StreamSession(decoders: [DecoderFormat(codec: .h264, format: .yuv420Bit8)], onState: { _ in })
        precondition(session.setKeyboardProfile(profile: profile))
        precondition(!session.sendKey(usage: 4, down: true))
        precondition(!session.sendKeyCombination(usages: [0xe0, 4]))
        precondition(!session.secureAttention() && !session.sendFocusCapsLock(capsLock: true))
        precondition(!session.sendText(text: "界🙂"))
        precondition(!session.sendPointer(display: 0, x: 30, y: 40))
        precondition(!session.sendRelativeMotion(display: 0, dx: 4, dy: -10))
        precondition(!session.sendButton(display: 0, button: 1, down: true, x: 20, y: 30))
        precondition(!session.sendWheel(display: 0, axis: 1, delta: -120))
        let pen = PenSample(display: 0, x: 1, y: 2, pressure: 800, tiltX: -4, tiltY: 7,
                            rotation: 40, touching: true, barrel: false, inverted: true)
        precondition(!session.sendPen(sample: pen) && !session.sendPenLeave(display: 0))
        precondition(!session.sendTouch(contacts: [TouchContact(id: 1, display: 0, x: 20, y: 30)]))
        let pad: any GameControllerSession = session
        let info = GamepadInfo(index: 1, kind: .playStation, name: "Fixture pad", motion: true, touchpad: true,
                               rumble: true, triggerRumble: true, light: true)
        precondition(info.kind.title == "a PlayStation controller")
        pad.gamepadConnected(info: info)
        let motion = GamepadMotion(gyroX: 1, gyroY: 2, gyroZ: 3, accelX: 4, accelY: 5, accelZ: 6)
        pad.sendGamepad(input: GamepadInput(index: 1, buttons: 3, leftX: .min, leftY: .max,
                                           rightX: -4, rightY: 5, leftTrigger: 0, rightTrigger: 100,
                                           motion: motion, touches: [GamepadTouch(finger: 1, x: 4, y: 7)]))
        pad.gamepadDisconnected(index: 1)
        let record = RecordedStates()
        let events = StreamEvents { record.receive($0) }
        withExtendedLifetime(events) {
            let callbacks = events.callbacks()
            "Attached".withCString { callbacks.gamepad_status(callbacks.context, 1, true, ARC_GAMEPAD_XBOX, $0) }
            var value = ArcGamepadFeedback(index: 1, low_frequency: 12, high_frequency: 34,
                                           left_trigger: 55, right_trigger: 99, has_light: true, light: 0)
            callbacks.gamepad_feedback(callbacks.context, &value)
            value.has_light = false
            callbacks.gamepad_feedback(callbacks.context, &value)
        }
        let received = record.snapshot()
        guard received.count == 3, case let .gamepadStatus(index, attached, kind, message) = received[0],
              case let .gamepadFeedback(on) = received[1], case let .gamepadFeedback(off) = received[2] else {
            preconditionFailure("Missing controller callbacks")
        }
        precondition(index == 1 && attached && kind == .xbox && message == "Attached")
        precondition(on.index == 1 && on.lowFrequency == 12 && on.highFrequency == 34)
        precondition(on.leftTrigger == 55 && on.rightTrigger == 99 && on.light == 0 && off.light == nil)
        precondition(!session.releaseAll())
    }
}
