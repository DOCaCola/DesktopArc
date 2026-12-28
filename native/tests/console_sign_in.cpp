// SPDX-License-Identifier: MPL-2.0
#include "agent_fixture.hpp"
#include "console_sign_in.hpp"
#include "installation.hpp"
#include "log.hpp"
#include "temp.hpp"
#include "win_pipe.hpp"
#include <nlohmann/json.hpp>
#include <atomic>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace arc::host;
using namespace arc::ipc::win;
using agent_test::require;
using Json = nlohmann::json;
using namespace std::chrono_literals;
constexpr char marker[] = "fixture-only-marker";
constexpr char account[] = "fixture@example.test";

std::wstring pipe_name(DWORD pid) {
    return LR"(\\.\pipe\DesktopArcFixtureConsole-)" + std::to_wstring(pid);
}
HANDLE open_pipe(const std::wstring &name) {
    return CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                       FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
}
void restricted_worker(const std::wstring &name) {
    wchar_t path[32768];
    auto size = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
    require(size && size < std::size(path));
    auto worker = network(path);
    pb::Hello hello;
    hello.set_instance_id(GetCurrentProcessId());
    require(name == pipe_name(DWORD(hello.instance_id())));
    worker->send(arc::frame(hello), agent_test::deadline());
    require(WaitForSingleObject(worker->process(), 4000) == WAIT_OBJECT_0);
    DWORD code;
    require(GetExitCodeProcess(worker->process(), &code) && !code);
}

struct Provider {
    Pipe pipe;
    explicit Provider(const std::wstring &name) : pipe(own(open_pipe(name), "open test pipe")) {}
    void send(const Json &message) {
        auto line = message.dump() + '\n';
        pipe.transfer(std::span<const char>(line), agent_test::deadline());
    }
    void ready(uint32_t session) { send({{"type", "ready"}, {"session", session}}); }
    void answer(bool success, std::string text) {
        send({{"type", "result"}, {"signed_in", success}, {"message", text}});
    }
    void closed() {
        char byte;
        try {
            pipe.transfer(std::span<char>(&byte, 1), agent_test::deadline());
            require(false);
        } catch (const std::system_error &error) {
            require(error.code().value() == ERROR_BROKEN_PIPE || error.code().value() == ERROR_PIPE_NOT_CONNECTED);
        }
    }
    void receive() {
        std::string line;
        char data[4096];
        auto until = agent_test::deadline();
        while (!line.ends_with('\n')) {
            auto count = pipe.transfer_some(std::span<char>(data), until);
            line.append(data, count);
            require(line.size() < 65536);
        }
        auto request = Json::parse(line);
        require(request.size() == 3 && request.at("type") == "sign_in" &&
                request.at("user_name") == account && request.at("password") == marker);
    }
};
using Result = pb::ConsoleSignInResult;
auto ask(ConsoleSignIn &server) {
    auto response = std::make_shared<std::promise<Result>>();
    auto future = response->get_future();
    pb::ConsoleSignIn credentials;
    credentials.set_user_name(account);
    credentials.set_password(marker);
    server.request({}, "Fixture", credentials, [response](Result result) { response->set_value(std::move(result)); });
    return future;
}
Result receive(std::future<Result> pending) {
    require(pending.wait_for(3s) == std::future_status::ready);
    return pending.get();
}
auto submit(ConsoleSignIn &server, Provider &provider) {
    // The existing provider protocol has no acknowledgement of ready.
    auto until = agent_test::deadline();
    while (arc::Clock::now() < until) {
        auto pending = ask(server);
        if (pending.wait_for(10ms) == std::future_status::timeout) {
            provider.receive();
            return pending;
        }
        require(pending.get().message().find("neither") != std::string::npos);
    }
    throw std::runtime_error("provider did not become ready");
}
void exercise(const std::wstring &name, Audit &audit) {
    DWORD session;
    require(ProcessIdToSessionId(GetCurrentProcessId(), &session));
    std::atomic_uint active = session;
    ConsoleSignIn::Settings settings{name, [&] { return active.load(); }, 500ms, 1200ms};
    ConsoleSignIn service(audit, settings);
    try {
        ConsoleSignIn duplicate(audit, settings);
        require(false);
    } catch (const std::system_error &error) {
        require(error.code().value() == ERROR_ACCESS_DENIED);
    }
    restricted_worker(name);
    require(receive(ask(service)).message().find("neither") != std::string::npos);
    {
        Provider wrong(name);
        wrong.ready(session + 1);
        wrong.closed();
    }
    {
        Provider silent(name);
        silent.closed();
    }
    {
        Provider older(name);
        older.ready(session);
        auto first = submit(service, older);
        Provider newer(name);
        newer.ready(session);
        // Wait for the service to read ready before the old result.
        auto connection = newer.pipe.release();
        require(FlushFileBuffers(connection.get()));
        newer.pipe = Pipe(std::move(connection));
        older.answer(true, "Original result");
        require(receive(std::move(first)).message() == "Original result");
        auto second = submit(service, newer);
        older.pipe.close();
        newer.answer(true, "New result");
        require(receive(std::move(second)).message() == "New result");
        auto third = submit(service, newer);
        newer.answer(true, "Still reachable");
        require(receive(std::move(third)).message() == "Still reachable");
    }
    {
        Provider provider(name);
        provider.ready(session);
        auto pending = submit(service, provider);
        require(receive(ask(service)).message().find("under way") != std::string::npos);
        provider.answer(false, "Fixture Windows reason");
        auto result = receive(std::move(pending));
        require(!result.signed_in() && result.message() == "Fixture Windows reason");
        active = session + 1;
        require(receive(ask(service)).message().find("neither") != std::string::npos);
        active = session;
        auto next = submit(service, provider);
        provider.answer(true, "Fixture success");
        require(receive(std::move(next)).signed_in());
        auto bad = submit(service, provider);
        provider.ready(session);
        require(receive(std::move(bad)).message().find("invalid") != std::string::npos);
        provider.closed();
    }
    {
        Provider provider(name);
        provider.ready(session);
        auto pending = submit(service, provider);
        require(receive(std::move(pending)).message().find("in time") != std::string::npos);
        provider.closed();
    }
    {
        Provider provider(name);
        provider.ready(session);
        auto pending = submit(service, provider);
        provider.answer(false, std::string(4097, 'x'));
        require(receive(std::move(pending)).message().find("invalid") != std::string::npos);
        provider.closed();
    }
    {
        Provider provider(name);
        provider.ready(session);
        auto pending = submit(service, provider);
        provider.pipe.close();
        require(receive(std::move(pending)).message().find("closed") != std::string::npos);
    }
}
} // namespace
int main(int argc, char **argv) try {
    if (argc != 2 || std::string_view(argv[1]) != "--service") {
        auto channel = arc::ipc::inherited_worker_channel(argc, argv);
        auto hello = arc::unframe<pb::Hello>(channel->receive(agent_test::deadline()));
        auto file = open_pipe(pipe_name(DWORD(hello.instance_id())));
        require(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
        return 0;
    }
    if (!agent_test::system_user())
        return 77;
    arc::test::Temp temp;
    {
        arc::log::Writer logs(temp.root, "fixture.log");
        Audit audit(temp.root);
        exercise(pipe_name(GetCurrentProcessId()), audit);
    }
    auto audit = arc::test::read(temp.root / "audit.log");
    require(audit.find("console_sign_in_result") != audit.npos && audit.find(account) != audit.npos &&
            audit.find("Fixture Windows reason") != audit.npos && audit.find("Fixture success") != audit.npos);
    for (auto &file : std::filesystem::directory_iterator(temp.root))
        require(arc::test::read(file.path()).find(marker) == std::string::npos);
    std::cout << "SYSTEM provider stand-in, restricted worker denial, session binding, busy, results, timeout, "
                 "reconnect, disconnect and audit passed" << std::endl;
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
