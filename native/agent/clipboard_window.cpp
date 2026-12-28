// SPDX-License-Identifier: MPL-2.0
#include "clipboard_window.hpp"
#include "applications.hpp"
#include "clipboard_formats.hpp"
#include "clipboard_content.hpp"
#include "desktop.hpp"
#include "log.hpp"
#include "session.hpp"
#include <cstring>
#include <objbase.h>
#include <utility>

namespace arc::agent {
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;
namespace clip = clipboard;
namespace {
void require(bool ok, const char *what) {
    if (!ok)
        throw std::system_error(GetLastError(), std::system_category(), what);
}
UINT format(const wchar_t *name) {
    auto result = RegisterClipboardFormatW(name);
    require(result != 0, "register clipboard format");
    return result;
}
struct Open {
    explicit Open(HWND window) {
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (OpenClipboard(window))
                return;
            Sleep(10);
        }
        throw std::runtime_error("clipboard remained busy");
    }
    ~Open() { CloseClipboard(); }
};
std::optional<std::string> get(UINT id, uint64_t limit) {
    if (!IsClipboardFormatAvailable(id))
        return {};
    auto memory = GetClipboardData(id);
    if (!memory)
        return {};
    auto size = GlobalSize(memory);
    if (!size || size > limit)
        return {};
    std::string bytes(size, 0);
    auto data = GlobalLock(memory);
    if (!data)
        return {};
    std::memcpy(bytes.data(), data, size);
    GlobalUnlock(memory);
    return bytes;
}
void put(UINT id, std::string_view bytes) {
    auto memory = GlobalAlloc(GMEM_MOVEABLE, std::max<size_t>(bytes.size(), 1));
    require(memory != nullptr, "allocate clipboard data");
    auto data = GlobalLock(memory);
    if (data) {
        std::memcpy(data, bytes.data(), bytes.size());
        GlobalUnlock(memory);
        if (SetClipboardData(id, memory))
            return; // Windows owns the handle now.
    }
    GlobalFree(memory);
    throw std::runtime_error("could not publish clipboard format");
}
bool zero_marker(UINT id) {
    auto data = get(id, 64);
    return data && data->size() >= 4 && data->compare(0, 4, std::string(4, 0)) == 0;
}
} // namespace

struct ClipboardWindow::Window {
    ClipboardWindow &owner;
    HWND hwnd = nullptr;
    const UINT html = format(L"HTML Format"), rtf = format(L"Rich Text Format"), png = format(L"PNG");
    const UINT exclude = format(L"ExcludeClipboardContentFromMonitorProcessing");
    const UINT history = format(L"CanIncludeInClipboardHistory"), cloud = format(L"CanUploadToCloudClipboard");
    const std::map<UINT, std::string> formats{{CF_UNICODETEXT, clip::text}, {html, clip::html},
        {rtf, clip::rtf}, {png, clip::png}, {CF_DIBV5, clip::png}};
    clip::Settings policy{false, false};
    clip::Sync sync{policy};
    ClipboardContent contents;
    bool listening = false, rendering = false, secure = true, outstanding = false;
    explicit Window(ClipboardWindow &queue) : owner(queue) {}
    void send(clip::Message message) {
        pb::AgentEvent event;
        *event.mutable_clipboard() = std::move(message);
        owner.publish(std::move(event));
    }
    void produce() {
        if (outstanding || secure)
            return;
        if (auto part = sync.produce()) {
            outstanding = true;
            send(std::move(*part));
        }
    }
    void clear() {
        sync.reset();
        contents.disconnect();
    }
    void desktop() {
        bool blocked = true;
        try {
            blocked = capture::input_desktop().secure();
        } catch (const std::system_error &) {
            // No clipboard access while the input desktop is unavailable.
        }
        if (secure != blocked) {
            secure = blocked;
            if (!secure)
                produce();
        }
    }
    void local(const pb::ClipboardFileList *files = nullptr) {
        if (!policy.send || GetClipboardOwner() == hwnd)
            return;
        desktop();
        if (secure)
            return;
        clip::Content content;
        {
            Open open(hwnd);
            if (GetClipboardOwner() == hwnd || IsClipboardFormatAvailable(format(L"DesktopArc.VirtualFiles")) ||
                (files && files->copy() != GetClipboardSequenceNumber()))
                return;
            content.sensitive = IsClipboardFormatAvailable(exclude) || zero_marker(history) || zero_marker(cloud);
            if (!content.sensitive || policy.sensitive) {
                auto limit = std::min<uint64_t>(policy.max_bytes, 128 * 1024 * 1024);
                if (auto data = get(CF_UNICODETEXT, limit * 2 + 2))
                    content.formats[clip::text] = clip::from_unicode(*data);
                if (auto data = get(html, limit + 4096))
                    if (auto fragment = clip::from_cf_html(*data))
                        content.formats[clip::html] = *fragment;
                if (auto data = get(rtf, limit + 16)) {
                    while (!data->empty() && !data->back())
                        data->pop_back();
                    content.formats[clip::rtf] = std::move(*data);
                }
                if (auto data = get(png, limit))
                    content.formats[clip::png] = std::move(*data);
                else {
                    auto dib = get(CF_DIBV5, 128 * 1024 * 1024);
                    if (!dib)
                        dib = get(CF_DIB, 128 * 1024 * 1024);
                    if (dib)
                        log::attempt([&] { content.formats[clip::png] = clip::to_png(*dib); });
                }
            }
        }
        if (files) {
            content.formats[clip::files] = files->list();
            content.formats.try_emplace(clip::text, files->names());
        }
        actions(sync.changed(std::move(content)));
    }
    void place() {
        if (rendering || secure || !contents.pending)
            return;
        Open open(hwnd);
        require(EmptyClipboard(), "replace clipboard");
        auto transfer = contents.publish();
        for (auto &[id, mime] : formats)
            if (std::ranges::find(transfer.mimes, mime) != transfer.mimes.end())
                SetClipboardData(id, nullptr);
        if (transfer.sensitive) {
            put(exclude, std::string(1, 0));
            put(history, std::string(4, 0));
            put(cloud, std::string(4, 0));
        }
    }
    void actions(clip::Actions list) {
        for (auto &entry : list) {
            if (auto message = std::get_if<clip::Message>(&entry))
                send(std::move(*message));
            else if (auto update = std::get_if<clip::PlaceDelayed>(&entry)) {
                bool files = std::ranges::find(update->mimes, clip::files) != update->mimes.end();
                contents.begin(std::move(*update), files);
                if (files)
                    actions(sync.needed(*contents.files, clip::files));
                else
                    place();
            } else if (auto data = std::get_if<clip::FormatReady>(&entry)) {
                if (data->mime == clip::files && data->sequence == contents.files &&
                    !secure && data->data.size() <= max_channel_message) {
                    pb::AgentEvent event;
                    event.set_client_file_list(std::move(data->data));
                    owner.publish(std::move(event));
                } else
                    contents.ready(std::move(*data));
            } else if (auto cancel = std::get_if<clip::TransferCancelled>(&entry)) {
                contents.cancel(cancel->sequence);
            }
        }
        produce();
    }
    void command(const Command &command) {
        if (command.has_clipboard_settings()) {
            auto &settings = command.clipboard_settings();
            clear();
            outstanding = false;
            policy = {settings.to_client(), settings.from_client(), settings.max_format_bytes(), settings.sync_sensitive()};
            sync.configure(policy);
            if (listening != policy.send) {
                if (policy.send)
                    require(AddClipboardFormatListener(hwnd), "subscribe to clipboard");
                else
                    RemoveClipboardFormatListener(hwnd);
                listening = policy.send;
            }
            // Empty messages are local IPC barriers only. No old owner's
            // data may follow this settings acknowledgement.
            send({});
            return;
        }
        if (command.has_clipboard_file_list()) {
            local(&command.clipboard_file_list());
            return;
        }
        auto &message = command.clipboard();
        if (message.body_case() == clip::Message::BODY_NOT_SET) {
            outstanding = false;
            produce();
        } else if (!secure || message.has_chunk() || message.has_cancel()) {
            actions(sync.receive(message));
        }
    }
    void render(UINT id, bool wait) {
        auto format = formats.find(id);
        if (!contents.owned || format == formats.end() || secure)
            return;
        auto sequence = contents.owned->sequence;
        auto &mime = format->second;
        if (wait && contents.receiving(sequence) && !contents.owned->formats.contains(mime)) {
            log::attempt([&] {
                auto window = GetOpenClipboardWindow();
                auto app = window ? apps::name(apps::process(window)) : "an app without a clipboard window";
                log::write(log::Level::Info, "Delayed clipboard data requested by " + app + " for " + mime);
            });
            actions(sync.needed(sequence, mime));
            const auto deadline = Clock::now() + 10s;
            while (!secure && contents.receiving(sequence) && !contents.owned->formats.contains(mime) &&
                   Clock::now() < deadline) {
                auto packet = owner.next(100);
                if (packet)
                    command(*packet);
                else if (owner.closed)
                    return;
                desktop();
            }
        }
        if (secure || !contents.owned || contents.owned->sequence != sequence ||
            !contents.owned->formats.contains(mime))
            return;
        auto &data = contents.owned->formats.at(mime);
        if (id == CF_UNICODETEXT)
            put(id, clip::to_unicode(data));
        else if (id == html)
            put(id, clip::to_cf_html(data) + char(0));
        else if (id == rtf)
            put(id, data + char(0));
        else if (id == CF_DIBV5)
            put(id, clip::to_dib(data));
        else
            put(id, data);
    }
    void message(UINT id, WPARAM w) {
        if (id == WM_CLIPBOARDUPDATE)
            local();
        else if (id == WM_RENDERFORMAT && !rendering) {
            desktop();
            rendering = true;
            log::attempt([&] { render(UINT(w), true); });
            rendering = false;
        } else if (id == WM_RENDERALLFORMATS) {
            Open open(hwnd);
            if (GetClipboardOwner() == hwnd)
                for (auto &[native, mime] : formats)
                    if (contents.owned && contents.owned->formats.contains(mime))
                        log::attempt([&] { render(native, false); });
        } else if (id == WM_DESTROYCLIPBOARD) {
            contents.owned.reset();
        }
    }
    static LRESULT CALLBACK proc(HWND window, UINT id, WPARAM w, LPARAM l) {
        auto self = reinterpret_cast<Window *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self && (id == WM_CLIPBOARDUPDATE || id == WM_RENDERFORMAT ||
                     id == WM_RENDERALLFORMATS || id == WM_DESTROYCLIPBOARD)) {
            log::attempt([&] { self->message(id, w); });
            return 0;
        }
        return DefWindowProcW(window, id, w, l);
    }
    void run() {
        WNDCLASSW type{};
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"DesktopArcClipboard";
        type.lpfnWndProc = proc;
        require(RegisterClassW(&type) != 0, "register clipboard window");
        hwnd = CreateWindowExW(0, type.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                               nullptr, type.hInstance, nullptr);
        require(hwnd != nullptr, "create clipboard window");
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        while (!owner.closed) {
            desktop();
            for (int i = 0; i < 16; ++i) {
                auto packet = owner.next(0);
                if (!packet)
                    break;
                log::attempt([&] { command(*packet); });
            }
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&message);
            log::attempt([&] { place(); });
            MsgWaitForMultipleObjectsEx(1, &owner.wake, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        if (listening)
            RemoveClipboardFormatListener(hwnd);
        DestroyWindow(hwnd);
        UnregisterClassW(type.lpszClassName, type.hInstance);
    }
};

ClipboardWindow::ClipboardWindow(Publish sink) : publish(std::move(sink)), wake(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    require(wake != nullptr, "create clipboard wake event");
    thread = std::jthread([this] { run(); });
}
ClipboardWindow::~ClipboardWindow() {
    closed = true;
    SetEvent(wake);
    changed.notify_all();
    thread.join();
    CloseHandle(wake);
}
void ClipboardWindow::run() {
    log::attempt([&] {
        auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(hr))
            throw std::system_error(hr, std::system_category(), "initialize clipboard apartment");
        log::attempt([&] { Window(*this).run(); });
        CoUninitialize();
    });
    closed = true;
}
void ClipboardWindow::post(const Command &command) {
    std::lock_guard lock(mutex);
    if (closed)
        throw std::runtime_error("clipboard unavailable");
    if (command.has_clipboard_settings()) {
        std::erase_if(pending, [](const auto &entry) { return entry.has_clipboard() || entry.has_clipboard_file_list(); });
        bytes = 0;
        for (auto &entry : pending)
            bytes += entry.ByteSizeLong();
    }
    if (pending.size() >= 2048 || bytes + command.ByteSizeLong() > 40 * 1024 * 1024)
        throw std::length_error("clipboard queue full");
    pending.push_back(command);
    bytes += command.ByteSizeLong();
    changed.notify_one();
    SetEvent(wake);
}
std::optional<ClipboardWindow::Command> ClipboardWindow::next(DWORD timeout) {
    std::unique_lock lock(mutex);
    if (timeout)
        changed.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return closed || !pending.empty(); });
    if (pending.empty() || closed)
        return {};
    auto command = std::move(pending.front());
    pending.pop_front();
    bytes -= command.ByteSizeLong();
    if (pending.empty())
        ResetEvent(wake);
    return command;
}
} // namespace arc::agent
