// SPDX-License-Identifier: MPL-2.0
#include "session_windows.hpp"
#include "../host/paste_report.hpp"
#include "agent_fixture.hpp"
#include "user_link.hpp"
#include "temp.hpp"
#include <iostream>
#include <future>
#include <thread>
#include <userenv.h>

namespace {
using namespace arc::user;
using namespace arc::ipc::win;
using namespace std::chrono_literals;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
HRESULT WINAPI busy_clipboard(IDataObject *) { return CLIPBRD_E_CANT_OPEN; }
// Exercise the real user loop over two local pipes, with a temporary menu
// and download directory. No clipboard listener or attended dialog is enabled.
void session() {
    arc::test::Temp temp;
    auto nonce = uint64_t(std::random_device{}()) + 1;
    auto pid = GetCurrentProcessId();
    auto until = steady_clock::now() + 10s;
    std::future<void> helper;
    Pipe commands(user_pipe(nonce) + L"-commands", true, static_cast<SECURITY_ATTRIBUTES *>(nullptr));
    Pipe events(user_pipe(nonce) + L"-events", false, static_cast<SECURITY_ATTRIBUTES *>(nullptr));
    auto downloads = temp.root / "host";
    auto cache = temp.root / "clipboard";
    fs::create_directories(cache / "old");
    std::ofstream(cache / "old" / "paste") << "stale";
    DWORD server_session;
    check(ProcessIdToSessionId(pid, &server_session), "identify test session");
    helper = std::async(std::launch::async, [&] {
        run_session(pid, server_session, nonce, downloads, temp.root, cache, busy_clipboard);
    });
    commands.accept(nullptr, pid, until);
    events.accept(nullptr, pid, until);
    auto receive = [&] {
        auto packet = receive_user(events, nullptr, until);
        pb::UserEvent event;
        require(packet.has_event() && event.ParseFromString(packet.event()), "missing event");
        return event;
    };
    require(receive().ready().process_id() == pid, "wrong helper");
    require(!fs::exists(cache / "old"), "old paste survived helper launch");
    auto submit = [&](const pb::UserCommand &command, uint64_t grant = 17) {
        Packet packet;
        packet.set_grant(grant);
        packet.set_command(command.SerializeAsString());
        send_user(commands, packet, nullptr);
    };
    pb::UserCommand policy;
    auto rule = policy.mutable_file_policy();
    rule->set_allowed(true);
    rule->set_may_send(true);
    rule->set_client_name("Peer");
    submit(policy);
    auto file = temp.root / "source.txt";
    std::string bytes(arc::files::chunk_size * 3 + 4, 'x');
    std::ofstream(file, std::ios::binary) << bytes;
    arc::files::Transfers client({temp.root / "client"});
    auto wire = [&](arc::files::Events batch) {
        for (auto &entry : batch)
            if (auto message = std::get_if<pb::FileMessage>(&entry)) {
                pb::UserCommand data;
                data.set_files(message->SerializeAsString());
                submit(data);
            }
    };
    bool attempted = false;
    auto placement = [&](const std::string &name, Packet::PasteFailure::Reason reason) {
        pb::FileList list;
        list.set_list(1);
        list.add_entries()->set_path(name);
        pb::UserCommand offer;
        offer.set_place_client_files(list.SerializeAsString());
        Packet outgoing;
        outgoing.set_command(offer.SerializeAsString());
        outgoing.set_grant(17);
        arc::host::PasteReport reports;
        reports.offer(outgoing);
        send_user(commands, outgoing, nullptr);
        auto reply = receive_user(events, nullptr, until);
        require(reply.has_paste_failure() && reply.paste_failure().reason() == reason, "paste failure reason");
        if (reason == Packet::PasteFailure::CLIPBOARD_BUSY)
            require(reply.paste_failure().hresult() == uint32_t(CLIPBRD_E_CANT_OPEN), "clipboard HRESULT");
        auto stale = reply;
        stale.set_grant(18);
        require(!reports.take(stale), "accepted stale grant");
        auto diagnostic = reports.take(reply);
        require(diagnostic && !reports.take(reply), "duplicate paste diagnostic");
        if (reason == Packet::PasteFailure::CLIPBOARD_BUSY)
            require(diagnostic->ends_with("HRESULT 0x800401D0"), "clipboard HRESULT format");
        reports.offer(outgoing);
        require(!reports.take(reply), "accepted obsolete offer");
    };
    auto drain = [&] {
        for (;;) {
            auto event = receive();
            if (event.has_report()) {
                if (event.report().stage() == pb::FILE_TRANSFER_STAGE_FINISHED)
                    return;
                require(event.report().stage() == pb::FILE_TRANSFER_STAGE_STARTED, "file transfer failed");
            } else {
                require(event.has_files(), "unexpected transfer event");
                if (!attempted) {
                    // Hold the transfer open while two independent offers fail.
                    attempted = true;
                    placement(std::string(150, 'a') + "/" + std::string(150, 'b'),
                              Packet::PasteFailure::NO_DESCRIPTORS);
                    placement("item.txt", Packet::PasteFailure::CLIPBOARD_BUSY);
                }
                Packet ack;
                ack.set_grant(17);
                ack.set_consumed(true);
                send_user(commands, ack, nullptr);
                wire(client.receive(event.files()));
                for (;;) {
                    auto more = client.produce();
                    if (more.empty())
                        break;
                    wire(std::move(more));
                }
            }
        }
    };
    wire(client.send({file}));
    drain();
    require(attempted && arc::test::read(downloads / file.filename()) == bytes, "received file mismatch");
    std::wstring name = file.native(), id = std::to_wstring(pid), grant = L"16";
    wchar_t *args[]{nullptr, nullptr, id.data(), grant.data(), name.data()};
    require(send_selection(5, args) == SendResult::stale, "old shortcut accepted");
    grant = L"17";
    args[3] = grant.data();
    require(send_selection(5, args) == SendResult::accepted, "current shortcut rejected");
    drain();
    require(arc::test::read(temp.root / "client" / file.filename()) == bytes, "Send to mismatch");
    pb::UserCommand end;
    end.set_session_ended(true);
    submit(end);
    pb::UserCommand shutdown;
    shutdown.set_shutdown(true);
    submit(shutdown);
    helper.get();
    require(!fs::exists(temp.root / "Peer (DesktopArc).lnk"), "menu entry leaked");
}

// The ordinary test runs both ends as the same user. This isolated service
// fixture runs the helper loop as LocalService, with no interactive desktop,
// real clipboard subscription, Send To directory or user profile data.
void service_session() {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"D:P(A;;GA;;;SY)(A;;GRGW;;;LS)", SDDL_REVISION_1, &security.lpSecurityDescriptor, nullptr),
          "create test pipe permissions");
    std::unique_ptr<void, decltype(&LocalFree)> acl(security.lpSecurityDescriptor, LocalFree);
    std::random_device random;
    auto nonce = (uint64_t(random()) << 32) | random();
    Pipe commands(user_pipe(nonce) + L"-commands", true, &security);
    Pipe events(user_pipe(nonce) + L"-events", false, &security);

    HANDLE raw;
    check(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE,
                     LOGON32_PROVIDER_DEFAULT, &raw), "create helper test logon");
    Handle token(raw);
    std::wstring path(32768, L'\0');
    auto length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    require(length && length < path.size(), "locate helper test");
    path.resize(length);
    std::wstring args = L"\"" + path + L"\" --child " + std::to_wstring(GetCurrentProcessId()) +
                        L" " + std::to_wstring(nonce);
    LPVOID block;
    check(CreateEnvironmentBlock(&block, token.get(), FALSE), "build helper test environment");
    std::unique_ptr<void, decltype(&DestroyEnvironmentBlock)> environment(block, DestroyEnvironmentBlock);
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child{};
    check(CreateProcessAsUserW(token.get(), path.c_str(), args.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, block, nullptr, &startup, &child),
          "start helper test");
    CloseHandle(child.hThread);
    Handle process(child.hProcess);
    auto until = steady_clock::now() + 10s;
    commands.accept(process.get(), child.dwProcessId, until);
    events.accept(process.get(), child.dwProcessId, until);
    auto packet = receive_user(events, nullptr, until);
    pb::UserEvent hello;
    require(packet.has_event() && hello.ParseFromString(packet.event()) && hello.has_ready() &&
                hello.ready().process_id() == child.dwProcessId && hello.ready().session_id() == 0,
            "wrong cross-account helper greeting");
    pb::UserCommand stop;
    stop.set_shutdown(true);
    Packet request;
    request.set_command(stop.SerializeAsString());
    send_user(commands, request, nullptr);
    DWORD code;
    require(WaitForSingleObject(process.get(), 5000) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(process.get(), &code) && !code, "helper did not exit cleanly");
}
} // namespace
int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--service") {
            if (!agent_test::system_user())
                return 77;
            service_session();
        } else if (argc == 4 && std::string_view(argv[1]) == "--child") {
            arc::test::Temp temp;
            run_session(std::stoul(argv[2]), 0, std::stoull(argv[3]), temp.root, {}, temp.root / "clipboard");
        } else {
            require(argc == 1, "unexpected arguments");
            session();
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
