// SPDX-License-Identifier: MPL-2.0
#include "session_windows.hpp"
#include "user_link.hpp"
#include "temp.hpp"
#include <iostream>
#include <future>
#include <thread>

namespace {
using namespace arc::user;
using namespace arc::ipc::win;
using namespace std::chrono_literals;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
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
    helper = std::async(std::launch::async, [&] { run_session(pid, nonce, downloads, temp.root, cache); });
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
    auto drain = [&] {
        for (;;) {
            auto event = receive();
            if (event.has_report()) {
                if (event.report().stage() == pb::FILE_TRANSFER_STAGE_FINISHED)
                    return;
                require(event.report().stage() == pb::FILE_TRANSFER_STAGE_STARTED, "file transfer failed");
            } else {
                require(event.has_files(), "unexpected transfer event");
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
    require(arc::test::read(downloads / file.filename()) == bytes, "received file mismatch");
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
} // namespace
int main() {
    try {
        session();
    } catch (const std::exception &error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
