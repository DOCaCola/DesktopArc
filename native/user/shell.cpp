// SPDX-License-Identifier: MPL-2.0
#include "shell.hpp"
#include <commctrl.h>
#include <wrl/client.h>
#include <system_error>

namespace arc::user {
using namespace std::chrono;
using Microsoft::WRL::ComPtr;
namespace {
void require(HRESULT result) {
    if (FAILED(result))
        throw std::system_error(int(result), std::system_category(), "DesktopArc user shell");
}
constexpr std::wstring_view suffix = L" (DesktopArc).lnk";
constexpr int allow = 100, watch = 101, decline = 102;
struct Timer {
    std::stop_token closed;
    steady_clock::time_point deadline, shown_at;
    bool enabled = false;
    bool expired() const { return closed.stop_requested() || steady_clock::now() >= deadline; }
    void enable(HWND window, bool on) {
        enabled = on;
        for (auto button : {allow, watch, decline})
            if (GetDlgItem(window, button))
                SendMessageW(window, TDM_ENABLE_BUTTON, button, on);
    }
    static HRESULT CALLBACK update(HWND window, UINT message, WPARAM button, LPARAM, LONG_PTR user) {
        auto &timer = *reinterpret_cast<Timer *>(user);
        if (message == TDN_CREATED) {
            timer.shown_at = steady_clock::now();
            timer.enable(window, false);
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        } else if (message == TDN_BUTTON_CLICKED && !timer.enabled && button != IDCANCEL)
            return S_FALSE;
        else if (message == TDN_TIMER) {
            if (timer.expired())
                SendMessageW(window, TDM_CLICK_BUTTON, IDCANCEL, 0);
            else {
                auto now = steady_clock::now();
                if (!timer.enabled && now - timer.shown_at >= 1s)
                    timer.enable(window, true);
                auto left = ceil<seconds>(timer.deadline - now).count();
                auto footer = L"Declining in " + std::to_wstring(left) + L" seconds";
                SendMessageW(window, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, LPARAM(footer.c_str()));
            }
        }
        return S_OK;
    }
};
} // namespace
std::wstring wide(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end())).native();
}
std::string utf8(const fs::path &path) {
    auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}
fs::path folder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    require(SHGetKnownFolderPath(id, 0, nullptr, &raw));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(raw, CoTaskMemFree);
    return name.get();
}
std::wstring shown(std::string_view name) {
    auto label = wide(name);
    std::erase_if(label, [](wchar_t c) {
        return c < 32 || (c >= 127 && c <= 159) || (c >= 0x2028 && c <= 0x202e) ||
               (c >= 0x2066 && c <= 0x2069);
    });
    if (label.size() > 64) {
        label.resize(64);
        if (IS_HIGH_SURROGATE(label.back()))
            label.pop_back();
    }
    return label.empty() ? L"Unnamed device" : label;
}
std::optional<pb::ApprovalReply> approval(const pb::ApprovalPrompt &prompt, std::stop_token cancel) {
    Timer timer{cancel, steady_clock::now() + seconds(prompt.seconds()), {}};
    if (timer.expired())
        return {};
    auto title = shown(prompt.requester_name()) +
        (prompt.control() ? L" requests control of this computer" : L" requests to view this computer");
    auto body = L"Device  " + shown(prompt.device_name()) + L"\nDevice key  " + wide(prompt.fingerprint()) +
                L"\n\nAllow only a request you expect from someone you know.";
    TASKDIALOG_BUTTON buttons[]{{allow, prompt.control() ? L"Allow control" : L"Allow view only"},
                                 {watch, L"Allow view only"}, {decline, L"Decline"}};
    if (!prompt.control())
        buttons[1] = buttons[2];
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.dwFlags = TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION;
    dialog.pszWindowTitle = L"DesktopArc";
    dialog.pszMainIcon = TD_WARNING_ICON;
    dialog.pszMainInstruction = title.c_str();
    dialog.pszContent = body.c_str();
    dialog.cButtons = prompt.control() ? 3 : 2;
    dialog.pButtons = buttons;
    dialog.nDefaultButton = decline;
    dialog.pszFooter = L"Unanswered requests are declined automatically.";
    dialog.pfCallback = Timer::update;
    dialog.lpCallbackData = LONG_PTR(&timer);
    int choice = 0;
    require(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr));
    if (timer.expired())
        return {};
    pb::ApprovalReply answer;
    answer.set_request(prompt.request());
    answer.set_choice(choice == allow ? pb::APPROVAL_CHOICE_ALLOW :
                      choice == watch ? pb::APPROVAL_CHOICE_ALLOW_VIEW_ONLY : pb::APPROVAL_CHOICE_DECLINE);
    return answer;
}

SendTo::SendTo(fs::path path) : directory(std::move(path)) {
    if (directory.empty())
        return;
    try {
        for (const auto &item : fs::directory_iterator(directory))
            if (item.path().filename().native().ends_with(suffix) && item.is_regular_file())
                fs::remove(item.path());
    } catch (const fs::filesystem_error &) {
        OutputDebugStringW(L"DesktopArc could not clean the Send To folder.");
        directory.clear();
    }
}
SendTo::~SendTo() {
    std::error_code error;
    if (!shortcut.empty())
        fs::remove(shortcut, error);
}
void SendTo::update(const fs::path &program, std::string client, uint64_t owner) try {
    if (directory.empty())
        return;
    if (!shortcut.empty()) {
        fs::remove(shortcut);
        shortcut.clear();
    }
    if (!owner)
        return;
    auto target = directory / (wide(files::portable_name(utf8(shown(client)))) + std::wstring(suffix));
    auto args = L"send " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(owner);
    ComPtr<IShellLinkW> link;
    require(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)));
    require(link->SetPath(program.c_str()));
    require(link->SetArguments(args.c_str()));
    ComPtr<IPersistFile> persistent;
    require(link.As(&persistent));
    require(persistent->Save(target.c_str(), TRUE));
    shortcut = std::move(target);
} catch (const std::system_error &) {
    OutputDebugStringW(L"DesktopArc could not update the Send To shortcut.");
}
} // namespace arc::user
