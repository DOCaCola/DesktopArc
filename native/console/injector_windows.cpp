// SPDX-License-Identifier: MPL-2.0
#include "console_input.hpp"
#include "applications.hpp"
#include "input_target.hpp"
#include "log.hpp"
#include "desktop.hpp"
#include "local_input.hpp"
#include <array>
#include <system_error>
#include <windows.h>

namespace arc::console {
namespace {
// The last input of the session shows up shortly after an injection.
constexpr DWORD injection_slack_ms = 250;
// GetTickCount after the last injection of this process
std::atomic<DWORD> last_injection;

INPUT keyboard(uint16_t virtual_key, uint16_t scan, DWORD flags) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki = {virtual_key, scan, flags, 0, 0};
    return input;
}
INPUT mouse(LONG x, LONG y, DWORD data, DWORD flags) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi = {x, y, data, flags, 0, 0};
    return input;
}
// A position across the virtual desktop from 0 to 65535
LONG across(int32_t pixel, int left, int size) {
    return LONG((int64_t(pixel) - GetSystemMetrics(left)) * 65535 / std::max(GetSystemMetrics(size) - 1, 1));
}
struct Translate {
    INPUT operator()(const KeyEvent &event) const {
        using Kind = keys::WindowsKey::Kind;
        const DWORD up = event.down ? 0 : KEYEVENTF_KEYUP;
        const auto [kind, code] = event.key;
        if (kind == Kind::Virtual)
            return keyboard(code, event.scan, up);
        return keyboard(0, code, KEYEVENTF_SCANCODE | up | (kind == Kind::Extended ? KEYEVENTF_EXTENDEDKEY : 0));
    }
    INPUT operator()(const UnicodeEvent &event) const {
        return keyboard(0, event.unit, KEYEVENTF_UNICODE | (event.down ? 0 : KEYEVENTF_KEYUP));
    }
    INPUT operator()(const Position &position) const {
        return mouse(across(position.x, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
                     across(position.y, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN), 0,
                     MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK);
    }
    INPUT operator()(const MotionEvent &motion) const {
        return mouse(motion.x, motion.y, 0, MOUSEEVENTF_MOVE);
    }
    INPUT operator()(const ButtonEvent &event) const {
        constexpr std::array<std::array<DWORD, 3>, 5> flags{{
            {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0},
            {MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0},
            {MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0},
            {MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1},
            {MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2},
        }};
        const auto &[down, up, data] = flags[event.button - 1];
        return mouse(0, 0, data, event.down ? down : up);
    }
    INPUT operator()(const WheelEvent &event) const {
        return mouse(0, 0, DWORD(event.delta), event.horizontal ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL);
    }
};

// Windows refuses input from a thread that is attached to another desktop. The
// desktop changes with UAC prompts, the lock screen and sign-in. Follow it and
// try once more.
template <typename F> void inject(const char *operation, F attempt) {
    auto accepted = [&] {
        const bool result = attempt();
        const auto error = GetLastError();
        last_injection = GetTickCount();
        SetLastError(error);
        return result;
    };
    if (accepted())
        return;
    capture::attach_to_input_desktop();
    if (!accepted())
        throw std::system_error(GetLastError(), std::system_category(), operation);
}

struct Destroy {
    using pointer = HSYNTHETICPOINTERDEVICE;
    void operator()(HSYNTHETICPOINTERDEVICE device) const { DestroySyntheticPointerDevice(device); }
};
// A pen or touch screen that appears when it is first used
class PointerDevice {
    POINTER_INPUT_TYPE type;
    ULONG contacts;
    std::unique_ptr<HSYNTHETICPOINTERDEVICE, Destroy> device;

  public:
    PointerDevice(POINTER_INPUT_TYPE type, ULONG contacts) : type(type), contacts(contacts) {}
    void send(std::span<const POINTER_TYPE_INFO> input) {
        if (!device)
            device.reset(CreateSyntheticPointerDevice(type, contacts, POINTER_FEEDBACK_DEFAULT));
        if (!device)
            throw std::system_error(GetLastError(), std::system_category(), "add a pen or touch screen");
        inject("inject pen or touch input", [&] {
            return InjectSyntheticPointerInput(device.get(), input.data(), UINT32(input.size()));
        });
    }
    void remove() { device.reset(); }
};

constexpr POINTER_FLAGS touching = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
// In the order of PenSample::Contact
constexpr POINTER_FLAGS pen_flags[]{POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE, POINTER_FLAG_DOWN | touching,
                                    POINTER_FLAG_UPDATE | touching, POINTER_FLAG_UP | POINTER_FLAG_INRANGE,
                                    POINTER_FLAG_UPDATE};
// In the order of TouchPoint::Contact
constexpr POINTER_FLAGS touch_flags[]{POINTER_FLAG_DOWN | touching, POINTER_FLAG_UPDATE | touching,
                                      POINTER_FLAG_UP};

bool toggled(int key) {
    return GetKeyState(key) & 1;
}

// Windows can cover a hung window with a stand-in owned by the desktop
// window manager. Resolve the original app when user32 exports the lookup.
HWND app_window(HWND window) {
    using Original = HWND(WINAPI *)(HWND);
    static const auto original = reinterpret_cast<Original>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "HungWindowFromGhostWindow"));
    if (original)
        if (auto hung = original(window))
            return hung;
    return window;
}

class WindowsInput final : public InputDesktop {
    PointerDevice pen{PT_PEN, 1}, screen{PT_TOUCH, Input::max_contacts};
    Responsiveness responsiveness;

    void check_target(Target target) {
        HWND window;
        if (target == Target::Pointer) {
            POINT point;
            if (!GetCursorPos(&point))
                return;
            window = WindowFromPoint(point);
        } else {
            window = GetForegroundWindow();
        }
        if (!window)
            return;
        window = app_window(window);
        auto id = apps::process(window);
        if (!id)
            return;
        const auto hung = IsHungAppWindow(window) ? id : 0;
        if (!responsiveness.changed(hung))
            return;
        if (hung)
            log::write(log::Level::Warning, "Input goes to an unresponsive app, " + apps::name(hung));
        else
            log::write(log::Level::Info, "Input goes to a responding app again");
    }

  public:
    void send(std::span<const InputEvent> events) override {
        std::vector<INPUT> inputs;
        for (const auto &event : events)
            inputs.push_back(std::visit(Translate{}, event));
        std::span<INPUT> waiting = inputs;
        inject("inject keyboard and mouse input", [&] {
            waiting = waiting.subspan(SendInput(UINT(waiting.size()), waiting.data(), sizeof(INPUT)));
            return waiting.empty();
        });
        // A click can include a move. Resolve its destination after SendInput.
        for (const auto &event : events)
            if (auto target = input_target(event); target != Target::None)
                log::attempt([&] { check_target(target); });
    }
    void move_pen(const PenSample &sample) override {
        POINTER_TYPE_INFO input{};
        input.type = PT_PEN;
        auto &info = input.penInfo;
        info.pointerInfo.pointerType = PT_PEN;
        info.pointerInfo.ptPixelLocation = {sample.position.x, sample.position.y};
        info.pointerInfo.pointerFlags = pen_flags[size_t(sample.contact)];
        if (sample.tool) {
            const auto &tool = *sample.tool;
            info.penFlags = (tool.barrel ? PEN_FLAG_BARREL : 0) | (tool.inverted ? PEN_FLAG_INVERTED : 0) |
                            (tool.eraser ? PEN_FLAG_ERASER : 0);
            info.penMask = PEN_MASK_PRESSURE | PEN_MASK_ROTATION | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
            info.pressure = tool.pressure;
            info.rotation = tool.rotation;
            info.tiltX = tool.tilt_x;
            info.tiltY = tool.tilt_y;
        }
        pen.send({&input, 1});
    }
    void touch(std::span<const TouchPoint> points) override {
        std::vector<POINTER_TYPE_INFO> frame;
        for (const auto &point : points) {
            POINTER_TYPE_INFO input{};
            input.type = PT_TOUCH;
            auto &info = input.touchInfo.pointerInfo;
            info.pointerType = PT_TOUCH;
            info.pointerId = point.id;
            info.ptPixelLocation = {point.position.x, point.position.y};
            info.pointerFlags = touch_flags[size_t(point.contact)] | (point.primary ? POINTER_FLAG_PRIMARY : 0);
            frame.push_back(input);
        }
        screen.send(frame);
    }
    void remove_devices() override {
        pen.remove();
        screen.remove();
    }
    bool caps_lock() const override { return toggled(VK_CAPITAL); }
    // Empty for characters that need other modifiers, for dead keys, and while
    // no window has the focus
    std::optional<LayoutKey> key_for(char16_t unit) const override {
        auto window = GetForegroundWindow();
        if (!window)
            return {};
        auto layout = GetKeyboardLayout(GetWindowThreadProcessId(window, nullptr));
        auto found = VkKeyScanExW(unit, layout);
        if (found == -1)
            return {};
        const auto key = LOBYTE(found);
        const auto scan = uint16_t(MapVirtualKeyExW(key, MAPVK_VK_TO_VSC, layout));
        for (bool shift : {false, true}) {
            std::array<BYTE, 256> state{};
            state[VK_SHIFT] = state[VK_LSHIFT] = shift ? 0x80 : 0;
            state[VK_CAPITAL] = caps_lock();
            std::array<WCHAR, 4> typed;
            // This flag keeps the state of the keyboard, with a pending dead key.
            constexpr UINT keep_state = 4;
            if (ToUnicodeEx(key, scan, state.data(), typed.data(), int(typed.size()), keep_state, layout) == 1 &&
                typed[0] == unit)
                return LayoutKey{key, scan, shift};
        }
        return {};
    }
};
} // namespace

std::unique_ptr<InputDesktop> open_input() {
    return std::make_unique<WindowsInput>();
}
desktoparc::v1::LockKeys lock_keys() {
    desktoparc::v1::LockKeys keys;
    keys.set_caps_lock(toggled(VK_CAPITAL));
    keys.set_num_lock(toggled(VK_NUMLOCK));
    keys.set_scroll_lock(toggled(VK_SCROLL));
    return keys;
}
std::optional<LocalInput> last_local_input() {
    LASTINPUTINFO last{sizeof(last), 0};
    if (!GetLastInputInfo(&last))
        throw std::system_error(GetLastError(), std::system_category(), "read the time of the last input");
    if (last.dwTime - last_injection <= injection_slack_ms)
        return {};
    return LocalInput{last.dwTime, GetTickCount() - last.dwTime};
}
} // namespace arc::console
