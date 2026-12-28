// SPDX-License-Identifier: MPL-2.0
#include "contract.hpp"
#include "win_pipe.hpp"
#include <credentialprovider.h>
#include <ntsecapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <cctype>
#include <iostream>
#include <source_location>
#include <string_view>

namespace {
using namespace arc::ipc::win;
using namespace arc::provider;
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
void require(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error("provider check failed at line " + std::to_string(at.line()));
}
void success(HRESULT hr, std::source_location at = std::source_location::current()) {
    if (FAILED(hr))
        throw std::runtime_error("HRESULT " + std::to_string(hr) + " at line " + std::to_string(at.line()));
}
template<class F> void immediate(F call) {
    auto before = Clock::now();
    call();
    require(Clock::now() - before < 500ms);
}
void pump(HANDLE event, DWORD milliseconds = 4000) {
    DWORD index;
    success(CoWaitForMultipleHandles(COWAIT_DEFAULT, milliseconds, 1, &event, &index));
    require(index == 0);
}
Handle worker() {
    auto snapshot = own(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0), "threads");
    THREADENTRY32 item{sizeof(item)};
    require(Thread32First(snapshot.get(), &item));
    do {
        if (item.th32OwnerProcessID != GetCurrentProcessId())
            continue;
        Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, item.th32ThreadID));
        PWSTR name = nullptr;
        if (thread && SUCCEEDED(GetThreadDescription(thread.get(), &name))) {
            bool found = std::wstring_view(name) == L"DesktopArc credential provider";
            LocalFree(name);
            if (found)
                return thread;
        }
    } while (Thread32Next(snapshot.get(), &item));
    return {};
}

struct Host {
    Handle endpoint = own(CreateNamedPipeW(fixture_pipe().c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                           PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 4, 65536, 65536, 0,
                                           nullptr), "fixture pipe");
    Pipe pipe{Handle{}};
    Handle thread;
    void ready() {
        auto event = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "accept event");
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        if (!ConnectNamedPipe(endpoint.get(), &operation)) {
            auto error = GetLastError();
            if (error == ERROR_IO_PENDING) {
                try {
                    pump(event.get());
                } catch (...) {
                    CancelIoEx(endpoint.get(), &operation);
                    DWORD bytes;
                    GetOverlappedResult(endpoint.get(), &operation, &bytes, TRUE);
                    throw;
                }
                DWORD bytes;
                require(GetOverlappedResult(endpoint.get(), &operation, &bytes, FALSE));
            } else {
                require(error == ERROR_PIPE_CONNECTED);
            }
        }
        pipe = Pipe(std::move(endpoint));
        DWORD session;
        require(ProcessIdToSessionId(GetCurrentProcessId(), &session));
        require(read() == Json{{"type","ready"}, {"session",session}});
        thread = worker();
        require(bool(thread));
    }
    void ended() {
        pump(thread.get());
        require(WaitForSingleObject(thread.get(), 0) == WAIT_OBJECT_0);
    }
    Json read(DWORD timeout = 3000) {
        char bytes[8192];
        std::string line;
        auto until = Clock::now() + std::chrono::milliseconds(timeout);
        while (!line.ends_with('\n')) {
            auto n = pipe.transfer_some(std::span<char>(bytes), until);
            line.append(bytes, n);
            require(line.size() < sizeof(bytes));
        }
        return Json::parse(line);
    }
    void send(std::string line) {
        line += '\n';
        pipe.transfer(std::span<const char>(line), Clock::now() + 2s);
    }
    void submit(std::string account = "example@test.invalid", std::string password = "fixture-only") {
        send(Json{{"type","sign_in"}, {"user_name",account}, {"password",password}}.dump());
    }
    void result(bool signed_in, DWORD timeout = 3000) {
        auto json = read(timeout);
        require(json.at("type") == "result" && json.at("signed_in") == signed_in);
        auto &message = json.at("message").get_ref<const std::string &>();
        require(message.empty() == signed_in);
        require(message.empty() || !std::isspace(static_cast<unsigned char>(message.back())));
        require(json.dump().find("fixture-only") == std::string::npos);
    }
};

struct Events final : ICredentialProviderEvents {
    std::atomic<ULONG> references{1};
    DWORD sta = GetCurrentThreadId();
    UINT_PTR expected = 77;
    Handle changed = own(CreateEventW(nullptr, FALSE, FALSE, nullptr), "changed");
    ICredentialProvider *nested = nullptr;
    HRESULT answer = S_OK;
    unsigned calls = 0;
    bool valid = true;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(ICredentialProviderEvents))
            return E_NOINTERFACE;
        *out = static_cast<ICredentialProviderEvents *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG left = --references;
        if (!left)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE CredentialsChanged(UINT_PTR context) override {
        valid &= context == expected && sta == GetCurrentThreadId();
        ++calls;
        if (nested) {
            auto start = Clock::now();
            valid &= nested->UnAdvise() == S_OK && Clock::now() - start < 500ms;
            nested = nullptr;
        }
        SetEvent(changed.get());
        return answer;
    }
    void next() {
        pump(changed.get());
        require(valid);
    }
};

void count(ICredentialProvider *provider, bool waiting) {
    DWORD count, selected;
    BOOL automatic;
    success(provider->GetCredentialCount(&count, &selected, &automatic));
    require(count == DWORD(waiting) && automatic == waiting);
    require(selected == (waiting ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT));
}
ComPtr<ICredentialProvider> create(const wchar_t *path) {
    auto dll = LoadLibraryW(path);
    require(dll != nullptr);
    auto factory = reinterpret_cast<decltype(&DllGetClassObject)>(GetProcAddress(dll, "DllGetClassObject"));
    auto unload = reinterpret_cast<decltype(&DllCanUnloadNow)>(GetProcAddress(dll, "DllCanUnloadNow"));
    require(factory && unload && unload() == S_FALSE);
    CLSID expected;
    success(CLSIDFromString(L"{EB52D84A-28C4-4B7A-A57C-6CE3330F4F0A}", &expected));
    ComPtr<IClassFactory> class_factory;
    require(factory(GUID_NULL, IID_PPV_ARGS(class_factory.GetAddressOf())) == CLASS_E_CLASSNOTAVAILABLE);
    success(factory(expected, IID_PPV_ARGS(class_factory.GetAddressOf())));
    ComPtr<ICredentialProvider> provider;
    require(class_factory->CreateInstance(class_factory.Get(), IID_PPV_ARGS(provider.GetAddressOf())) ==
            CLASS_E_NOAGGREGATION);
    success(class_factory->CreateInstance(nullptr, IID_PPV_ARGS(provider.GetAddressOf())));
    require(provider->SetUsageScenario(CPUS_CREDUI, 0) == E_NOTIMPL);
    success(provider->SetUsageScenario(CPUS_LOGON, 0));
    count(provider.Get(), false);
    DWORD fields;
    success(provider->GetFieldDescriptorCount(&fields));
    require(fields == 1);
    CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR *field;
    success(provider->GetFieldDescriptorAt(0, &field));
    require(field->cpft == CPFT_LARGE_TEXT && std::wstring_view(field->pszLabel) == L"DesktopArc");
    CoTaskMemFree(field->pszLabel);
    CoTaskMemFree(field);
    return provider;
}
using Credential = ComPtr<ICredentialProviderCredential>;
Credential take(ICredentialProvider *provider) {
    count(provider, true);
    Credential credential;
    success(provider->GetCredentialAt(0, credential.GetAddressOf()));
    BOOL automatic;
    success(credential->SetSelected(&automatic));
    require(automatic);
    return credential;
}
struct Packed {
    CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION value{};
    ~Packed() {
        if (value.rgbSerialization) {
            SecureZeroMemory(value.rgbSerialization, value.cbSerialization);
            CoTaskMemFree(value.rgbSerialization);
        }
    }
};
void empty(const Credential &credential) {
    CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE response;
    Packed output;
    success(credential->GetSerialization(&response, &output.value, nullptr, nullptr));
    require(response == CPGSR_NO_CREDENTIAL_NOT_FINISHED && !output.value.rgbSerialization);
}
void packed(const Credential &credential, bool unlock, std::wstring_view domain, std::wstring_view user) {
    CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE response;
    Packed output;
    auto &data = output.value;
    success(credential->GetSerialization(&response, &data, nullptr, nullptr));
    require(response == CPGSR_RETURN_CREDENTIAL_FINISHED && data.clsidCredentialProvider == class_id);
    using Header = KERB_INTERACTIVE_UNLOCK_LOGON;
    require(data.rgbSerialization && data.cbSerialization >= sizeof(Header));
    auto &header = *reinterpret_cast<Header *>(data.rgbSerialization);
    require(header.Logon.MessageType == (unlock ? KerbWorkstationUnlockLogon : KerbInteractiveLogon));
    require(!header.LogonId.LowPart && !header.LogonId.HighPart);
    size_t offset = sizeof(Header);
    auto check = [&](LSA_UNICODE_STRING value, std::wstring_view expected) {
        require(reinterpret_cast<size_t>(value.Buffer) == offset && value.MaximumLength == value.Length);
        require(offset + value.Length <= data.cbSerialization && value.Length == expected.size() * sizeof(wchar_t));
        require(!memcmp(data.rgbSerialization + offset, expected.data(), value.Length));
        offset += value.Length;
    };
    check(header.Logon.LogonDomainName, domain);
    check(header.Logon.UserName, user);
    check(header.Logon.Password, L"fixture-only");
    require(offset == data.cbSerialization);
    empty(credential);
}
struct Fixture {
    ComPtr<ICredentialProvider> provider;
    ComPtr<Events> events;
    Host host;
    explicit Fixture(const wchar_t *path) : provider(create(path)) {
        events.Attach(new Events);
        advise();
        host.ready();
    }
    void advise() {
        immediate([&] { success(provider->Advise(events.Get(), events->expected)); });
    }
    void stop() {
        immediate([&] { success(provider->UnAdvise()); });
        count(provider.Get(), false);
    }
};
void accounts(const wchar_t *path) {
    Fixture test(path);
    auto &host = test.host;
    auto &events = test.events;
    auto provider = test.provider.Get();
    host.send("{");
    host.result(false);
    host.submit();
    events->next();
    auto old = take(provider);
    packed(old, false, L"", L"example@test.invalid");
    count(provider, false);
    success(old->ReportResult(0, 0, nullptr, nullptr));
    // No STA pumping here. The service must hear the outcome first.
    host.result(true);
    events->next();
    success(provider->SetUsageScenario(CPUS_UNLOCK_WORKSTATION, 0));
    host.submit(R"(DOMAIN\Example)");
    events->next();
    auto next = take(provider);
    require(old.Get() != next.Get());
    packed(next, true, L"DOMAIN", L"Example");
    success(old->ReportResult(0, 0, nullptr, nullptr));
    success(next->ReportResult(NTSTATUS(0xc000006d), 0, nullptr, nullptr));
    host.result(false);
    events->next();
    host.submit("local");
    events->next();
    auto local = take(provider);
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD size = std::size(computer);
    require(GetComputerNameExW(ComputerNameNetBIOS, computer, &size));
    packed(local, true, computer, L"local");
    success(local->ReportResult(0, 0, nullptr, nullptr));
    test.stop();
    host.result(true);
    host.ended();
}

void queued() {
    // Observe the marshalled call without dispatching it.
    require(MsgWaitForMultipleObjectsEx(0, nullptr, 3000, QS_POSTMESSAGE | QS_SENDMESSAGE,
                                        MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0);
}
void teardown(const wchar_t *path) {
    {
        Fixture test(path);
        test.host.submit();
        test.events->next();
        auto credential = take(test.provider.Get());
        packed(credential, false, L"", L"example@test.invalid");
        test.host.pipe.close();
        success(credential->ReportResult(NTSTATUS(0xc000006d), 0, nullptr, nullptr));
        test.events->next();
        count(test.provider.Get(), false);
        test.stop();
        test.host.ended();
    }
    {
        Fixture test(path);
        test.host.submit();
        test.events->next();
        auto credential = take(test.provider.Get());
        test.stop();
        empty(credential);
        test.host.ended();
        require(test.events->calls == 1);
    }
    {
        Fixture test(path);
        test.events->nested = test.provider.Get();
        test.host.submit();
        test.events->next();
        test.host.ended();
        require(test.events->calls == 1);
        count(test.provider.Get(), false);
    }
    {
        Fixture test(path);
        test.host.submit();
        // Wait for the COM call without dispatching it until after stop.
        queued();
        count(test.provider.Get(), true);
        test.stop();
        test.host.ended();
        require(test.events->calls == 0);
    }
    {
        Fixture test(path);
        test.host.submit();
        test.events->next();
        auto credential = take(test.provider.Get());
        immediate([&] { test.provider.Reset(); });
        empty(credential);
        test.host.ended();
        require(test.events->calls == 1);
    }
    {
        Fixture test(path);
        test.host.submit();
        test.events->next();
        auto credential = take(test.provider.Get());
        packed(credential, false, L"", L"example@test.invalid");
        test.events->nested = test.provider.Get();
        success(credential->ReportResult(0, 0, nullptr, nullptr));
        test.host.result(true);
        test.events->next();
        test.host.ended();
        require(test.events->calls == 2);
    }
    {
        Fixture test(path);
        test.stop();
        test.host.ended();
        require(test.events->calls == 0);
    }
    {
        Fixture test(path);
        test.host.submit();
        test.events->next();
        Host successor;
        ++test.events->expected;
        test.advise();
        ++test.events->expected;
        test.advise();
        test.host.ended();
        successor.ready();
        successor.submit();
        test.events->next();
        count(test.provider.Get(), true);
        test.stop();
        successor.ended();
    }
    {
        Fixture test(path);
        test.events->answer = E_FAIL;
        test.host.submit();
        test.events->next();
        test.host.result(false);
        count(test.provider.Get(), false);
        test.host.pipe.close();
        Host again;
        auto start = Clock::now();
        again.ready();
        require(Clock::now() - start >= 1800ms);
        test.stop();
        again.ended();
    }
}
void timeout(const wchar_t *path) {
    Fixture test(path);
    auto start = Clock::now();
    test.host.submit();
    test.events->next();
    auto stale = take(test.provider.Get());
    test.host.result(false, 55000);
    require(Clock::now() - start >= 49s);
    empty(stale);
    test.events->next();

    // Leave the worker blocked in its first COM notification. Neither
    // an already issued credential nor a fresh enumeration may outlive it.
    test.host.submit();
    queued();
    auto held = take(test.provider.Get());
    Sleep(50100);
    empty(held);
    count(test.provider.Get(), false);
    test.events->next();
    count(test.provider.Get(), false);
    test.host.result(false);
    test.events->next();
    count(test.provider.Get(), false);
    test.stop();
    test.host.ended();
}
} // namespace

int wmain(int argc, wchar_t **argv) try {
    require(argc == 2 || argc == 3 || (argc == 4 && std::wstring_view(argv[3]) == L"--timeout"));
    success(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    create(argv[1]); // Never Advise the production class in a test.
    std::cout << "Production COM class and idle provider passed" << std::endl;
    if (argc == 3) {
        accounts(argv[2]);
        std::cout << "Logon, unlock, account packing and results passed" << std::endl;
        teardown(argv[2]);
        std::cout << "COM callbacks, shutdown, replacement and retry passed" << std::endl;
    } else if (argc == 4) {
        timeout(argv[2]);
        std::cout << "50 s result timeout and worker exit passed" << std::endl;
    }
    require(!worker());
    CoUninitialize();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
