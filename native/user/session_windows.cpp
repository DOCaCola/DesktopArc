// SPDX-License-Identifier: MPL-2.0
#include "session_windows.hpp"
#include "user_link.hpp"
#include "desktop.hpp"
#include <shellapi.h>
#include <wrl/client.h>
#include <bcrypt.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <condition_variable>

namespace arc::user {
using namespace ipc::win;
using namespace std::chrono_literals;
namespace {
constexpr wchar_t window_class[] = L"DesktopArc.SendTo";
struct Ole {
    Ole() {
        if (FAILED(OleInitialize(nullptr)))
            throw std::runtime_error("initialize user desktop");
    }
    ~Ole() { OleUninitialize(); }
};
fs::path executable() {
    std::wstring name(32768, 0);
    auto length = GetModuleFileNameW(nullptr, name.data(), DWORD(name.size()));
    check(length && length < name.size(), "locate helper executable");
    name.resize(length);
    return name;
}
struct Cache {
    fs::path root;
    explicit Cache(fs::path path) : root(std::move(path)) { clear(); }
    void clear() const {
        // An application may still have a stream open. Retry leftovers on
        // the next list and never reuse another data object's directory.
        std::error_code error;
        fs::remove_all(root, error);
    }
    fs::path allocate() const {
        uint64_t id;
        if (BCryptGenRandom(nullptr, PUCHAR(&id), sizeof id, BCRYPT_USE_SYSTEM_PREFERRED_RNG))
            throw std::runtime_error("allocate paste directory");
        fs::create_directories(root);
        return root / std::to_wstring(id);
    }
    ~Cache() { clear(); }
};
class Session {
    Pipe input, output;
    Handle wake = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "helper wake");
    Handle stopped = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "helper stop");
    std::mutex mutex, writing;
    std::condition_variable_any room;
    size_t queued = 0, buffered = 0;
    std::deque<Packet> incoming;
    std::deque<std::string> outgoing;
    UserFiles files;
    SendTo menu;
    Cache cache;
    decltype(&OleSetClipboard) put;
    uint64_t offer = 0;
    using Failure = Packet::PasteFailure;
    Microsoft::WRL::ComPtr<IDataObject> placed;
    HWND window = nullptr;
    bool watch = false, waiting = false, fetching = false, replace = false;
    DWORD last_copy = 0;
    bool sensitive = false;
    bool desktop() const {
        try {
            return !capture::input_desktop().secure();
        } catch (const std::system_error &) {
            return false;
        }
    }
    static bool private_copy() {
        auto excluded = [](const wchar_t *name) {
            auto handle = GetClipboardData(RegisterClipboardFormatW(name));
            if (!handle || GlobalSize(handle) < sizeof(DWORD))
                return false;
            auto data = static_cast<const DWORD *>(GlobalLock(handle));
            if (!data)
                return true;
            bool blocked = *data == 0;
            GlobalUnlock(handle);
            return blocked;
        };
        return IsClipboardFormatAvailable(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing")) ||
               excluded(L"CanIncludeInClipboardHistory") || excluded(L"CanUploadToCloudClipboard");
    }
    void forget_copy() {
        pb::UserCommand clear;
        clear.mutable_share_files();
        files.command(clear);
    }
    uint64_t grant = 0, prompt = 0, request = 0;
    std::optional<bool> result;
    std::jthread dialog;

    void read(std::stop_token cancel) {
        try {
            while (!cancel.stop_requested()) {
                auto packet = receive_user(input, stopped.get());
                auto size = packet.ByteSizeLong();
                std::unique_lock lock(mutex);
                if (!room.wait(lock, cancel, [&] { return incoming.size() < 256 && queued + size <= max_frame; }))
                    break;
                queued += size;
                incoming.push_back(std::move(packet));
                SetEvent(wake.get());
            }
        } catch (const std::exception &) {
            SetEvent(stopped.get());
        }
    }
    void failed(uint64_t number, Failure::Reason reason, HRESULT status = S_OK) {
        Packet packet;
        packet.set_grant(grant);
        packet.set_paste_offer(number);
        auto failure = packet.mutable_paste_failure();
        failure->set_reason(reason);
        failure->set_hresult(uint32_t(status));
        std::lock_guard lock(writing);
        send_user(output, packet, stopped.get());
    }
    void publish(const pb::UserEvent &event, uint64_t owner) {
        Packet packet;
        packet.set_event(event.SerializeAsString());
        packet.set_grant(owner);
        std::lock_guard lock(writing);
        send_user(output, packet, stopped.get());
    }
    void actions(Actions batch) {
        for (auto &item : batch) {
            if (auto local = std::get_if<PasteResult>(&item)) {
                if (local->request == request)
                    result = local->error.empty();
                continue;
            }
            auto &event = std::get<pb::UserEvent>(item);
            if (!event.has_files()) {
                publish(event, grant);
                continue;
            }
            buffered += event.files().size();
            if (buffered > max_frame || outgoing.size() >= 512)
                throw std::length_error("file reply queue full");
            outgoing.push_back(std::move(*event.mutable_files()));
        }
    }
    void flush() {
        if (!grant || waiting)
            return;
        if (outgoing.empty())
            actions(files.produce());
        if (!outgoing.empty()) {
            pb::UserEvent event;
            buffered -= outgoing.front().size();
            event.set_files(std::move(outgoing.front()));
            outgoing.pop_front();
            publish(event, grant);
            waiting = true;
        }
    }
    void command(const Packet &packet) {
        if (packet.has_consumed()) {
            if (packet.grant() == grant)
                waiting = false;
            return;
        }
        pb::UserCommand message;
        if (!packet.has_command() || !message.ParseFromString(packet.command()))
            throw std::invalid_argument("invalid user command");
        if (message.has_shutdown()) {
            SetEvent(stopped.get());
        } else if (message.has_ask_approval()) {
            prompt = message.ask_approval().request();
            dialog = std::jthread([this, ask = message.ask_approval()](std::stop_token cancel) {
                try {
                    Ole ole;
                    if (auto choice = approval(ask, cancel)) {
                        pb::UserEvent event;
                        *event.mutable_approval_reply() = *choice;
                        publish(event, 0);
                    }
                } catch (const std::exception &) {
                    SetEvent(stopped.get());
                }
            });
        } else if (message.has_close_approval()) {
            if (message.close_approval() == prompt)
                dialog.request_stop();
        } else if (message.has_file_policy()) {
            grant = packet.grant();
            actions(files.command(message));
            auto &policy = message.file_policy();
            if (packet.watch_copies() && policy.may_send()) {
                sensitive = packet.sync_sensitive();
                last_copy = GetClipboardSequenceNumber();
                check(AddClipboardFormatListener(window), "subscribe to file copies");
                watch = true;
            }
            menu.update(executable(), policy.client_name(), policy.may_send() ? grant : 0);
        } else if (grant && grant == packet.grant()) {
            if (message.has_session_ended()) {
                if (watch)
                    RemoveClipboardFormatListener(window);
                watch = waiting = false;
                buffered = 0;
                outgoing.clear();
                menu.update({}, {}, 0);
                actions(files.command(message));
                grant = 0;
                replace = true;
            } else if (message.has_files() || message.has_place_client_files() || message.has_cancel_files()) {
                if (message.has_files() && watch && (last_copy != GetClipboardSequenceNumber() || !desktop()))
                    forget_copy();
                try {
                    actions(files.command(message));
                } catch (const std::invalid_argument &) {
                    if (message.has_place_client_files())
                        failed(packet.paste_offer(), Failure::INVALID_OFFER);
                    return;
                }
                if (message.has_place_client_files()) {
                    offer = packet.paste_offer();
                    replace = true;
                }
            }
        }
    }
    void pump() {
        for (int i = 0; i < 16; ++i) {
            std::unique_lock lock(mutex);
            if (incoming.empty()) {
                ResetEvent(wake.get());
                break;
            }
            auto packet = std::move(incoming.front());
            incoming.pop_front();
            queued -= packet.ByteSizeLong();
            lock.unlock();
            room.notify_one();
            command(packet);
        }
        flush();
    }
    bool fetch(uint64_t list, uint32_t entry, const fs::path &directory) {
        if (fetching || !grant || replace)
            return false;
        fetching = true;
        struct Guard {
            bool &busy;
            ~Guard() { busy = false; }
        } guard{fetching};
        result.reset();
        auto owner = grant;
        actions(files.request(++request, list, entry, directory));
        flush();
        HANDLE handles[]{stopped.get(), wake.get()};
        while (owner == grant && !result) {
            if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
                return false;
            pump();
        }
        return owner == grant && result.value_or(false);
    }
    void clear() {
        if (placed && OleIsCurrentClipboard(placed.Get()) == S_OK)
            OleSetClipboard(nullptr);
        placed.Reset();
    }
    void place() {
        replace = false;
        clear();
        cache.clear();
        if (!files.clipboard() || !desktop())
            return;
        Microsoft::WRL::ComPtr<IDataObject> next;
        try {
            next.Attach(virtual_files(*files.clipboard(), cache.allocate(),
                [this](auto list, auto index, auto &path) { return fetch(list, index, path); }));
        } catch (const std::invalid_argument &) {
            return failed(offer, Failure::NO_DESCRIPTORS);
        } catch (const std::exception &) {
            return failed(offer, Failure::PREPARATION_FAILED);
        }
        auto status = put(next.Get());
        if (FAILED(status))
            return failed(offer, Failure::CLIPBOARD_BUSY, status);
        placed = std::move(next);
    }
    void copy() {
        if (!watch || GetClipboardSequenceNumber() == last_copy)
            return;
        forget_copy();
        if (!desktop())
            return;
        pb::UserCommand message;
        auto copied = message.mutable_share_files();
        {
            for (int i = 0; !OpenClipboard(window); ++i) {
                if (i == 9)
                    return;
                Sleep(10);
            }
            struct Unlock { ~Unlock() { CloseClipboard(); } } unlock;
            if (IsClipboardFormatAvailable(CF_HDROP) && (sensitive || !private_copy())) {
                auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
                if (drop) {
                    auto count = DragQueryFileW(drop, UINT_MAX, nullptr, 0);
                    for (UINT i = 0; i < count; ++i) {
                        auto length = DragQueryFileW(drop, i, nullptr, 0);
                        std::wstring name(length + 1, 0);
                        if (!length || DragQueryFileW(drop, i, name.data(), length + 1) != length)
                            throw std::invalid_argument("invalid clipboard path");
                        name.resize(length);
                        copied->add_paths(utf8(name));
                    }
                }
            }
            last_copy = GetClipboardSequenceNumber();
            copied->set_copy(last_copy);
        }
        actions(files.command(message));
    }
    SendResult send(const COPYDATASTRUCT &data) {
        if (!grant || !files.may_send())
            return SendResult::denied;
        if (grant != data.dwData)
            return SendResult::stale;
        if (fetching)
            return SendResult::busy;
        if (data.cbData > max_channel_message)
            return SendResult::too_large;
        pb::SendFilesRequest request;
        if (!request.ParseFromArray(data.lpData, int(data.cbData)) || request.paths().empty())
            return SendResult::invalid;
        files::Paths selection;
        for (auto &path : request.paths())
            selection.emplace_back(wide(path));
        actions(files.send(selection));
        SetEvent(wake.get());
        return SendResult::accepted;
    }
    static LRESULT CALLBACK handle(HWND hwnd, UINT id, WPARAM w, LPARAM l) {
        auto self = reinterpret_cast<Session *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        try {
            if (self && id == WM_COPYDATA && l)
                return LRESULT(self->send(*reinterpret_cast<COPYDATASTRUCT *>(l)));
            if (self && id == WM_CLIPBOARDUPDATE)
                self->copy();
        } catch (const std::length_error &) {
            return LRESULT(SendResult::too_large);
        } catch (const std::exception &) {
            return LRESULT(SendResult::unreadable);
        }
        return DefWindowProcW(hwnd, id, w, l);
    }
  public:
    Session(DWORD service, DWORD server_session, uint64_t nonce, fs::path downloads, fs::path send_to,
            fs::path clipboard, decltype(&OleSetClipboard) setter)
        : input(user_pipe(nonce) + L"-commands", false, service, server_session),
          output(user_pipe(nonce) + L"-events", true, service, server_session),
          files(std::move(downloads)), menu(std::move(send_to)), cache(std::move(clipboard)), put(setter) {}
    ~Session() {
        SetEvent(stopped.get());
        dialog.request_stop();
        if (watch)
            RemoveClipboardFormatListener(window);
        clear();
        if (window)
            DestroyWindow(window);
    }
    void run() {
        DWORD session;
        check(ProcessIdToSessionId(GetCurrentProcessId(), &session), "identify console");
        WNDCLASSW type{};
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = window_class;
        type.lpfnWndProc = handle;
        check(RegisterClassW(&type), "register file helper");
        auto title = std::to_wstring(GetCurrentProcessId());
        window = CreateWindowExW(0, window_class, title.c_str(), 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                 type.hInstance, nullptr);
        check(window != nullptr, "create file helper");
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        pb::UserEvent hello;
        hello.mutable_ready()->set_process_id(GetCurrentProcessId());
        hello.mutable_ready()->set_session_id(session);
        publish(hello, 0);
        std::jthread reader([this](std::stop_token cancel) {
            std::stop_callback stop(cancel, [&] { SetEvent(stopped.get()); });
            read(cancel);
        });
        HANDLE handles[]{stopped.get(), wake.get()};
        while (MsgWaitForMultipleObjectsEx(2, handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_OBJECT_0) {
            pump();
            if (replace)
                place();
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&message);
        }
    }
};
} // namespace

void run_session(DWORD service, DWORD server_session, uint64_t nonce, fs::path downloads, fs::path send_to,
                 fs::path clipboard, decltype(&OleSetClipboard) setter) {
    Ole ole;
    Session(service, server_session, nonce, std::move(downloads), std::move(send_to), std::move(clipboard), setter).run();
}

SendResult send_selection(int argc, wchar_t **argv) {
    if (argc < 5)
        return SendResult::invalid;
    auto pid = number(argv[2]), grant = number(argv[3]);
    auto target = FindWindowExW(HWND_MESSAGE, nullptr, window_class, argv[2]);
    DWORD actual = 0;
    if (!target || !GetWindowThreadProcessId(target, &actual) || pid != actual)
        return SendResult::unavailable;
    pb::SendFilesRequest request;
    for (int i = 4; i < argc; ++i)
        request.add_paths(utf8(argv[i]));
    auto bytes = request.SerializeAsString();
    COPYDATASTRUCT data{ULONG_PTR(grant), DWORD(bytes.size()), bytes.data()};
    DWORD_PTR accepted = 0;
    return SendMessageTimeoutW(target, WM_COPYDATA, 0, LPARAM(&data), SMTO_BLOCK | SMTO_ABORTIFHUNG,
                               30000, &accepted) ? SendResult(accepted) : SendResult::timeout;
}
} // namespace arc::user
