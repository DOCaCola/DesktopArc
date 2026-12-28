// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "contract.hpp"
#include "win_pipe.hpp"
#include <credentialprovider.h>
#include <mutex>
#include <wrl/client.h>
#include <atomic>
#include <vector>

namespace arc::provider {
using Serialization = CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION;
struct Account {
    std::wstring name, password;
    Account() = default;
    Account(const Account &) = delete;
    ~Account() {
        SecureZeroMemory(name.data(), name.size() * sizeof(wchar_t));
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
};
HRESULT pack(const Account &, bool unlock, Serialization &) noexcept;

struct Lock {
    SRWLOCK handle = SRWLOCK_INIT;
    void lock() noexcept { AcquireSRWLockExclusive(&handle); }
    void unlock() noexcept { ReleaseSRWLockExclusive(&handle); }
};
enum class Stage { Offered, Submitted, Answered, Withdrawn };
enum class Reason { Windows, Packing, Notification, Timeout, Closed };
struct Result {
    Reason reason = Reason::Closed;
    HRESULT code = E_ABORT;
};

// Keep each credential bound to one offer even if LogonUI holds it beyond
// its deadline. The pipe thread withdraws on every exit, including shutdown.
class Offer {
    Lock lock;
    Stage stage = Stage::Offered;
    std::unique_ptr<Account> account;
    Result result;
    void finish(Result) noexcept;
    bool available() noexcept;
  public:
    const ipc::win::Deadline deadline;
    ipc::win::Handle answered;
    explicit Offer(std::unique_ptr<Account>);
    bool waiting() noexcept;
    CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE serialize(bool unlock, Serialization &) noexcept;
    void report(NTSTATUS status) noexcept;
    void rejected(HRESULT code) noexcept;
    void cancel() noexcept;
    Result withdraw(bool expired) noexcept;
};

using Microsoft::WRL::ComPtr;
template<class Interface> class Object : public Interface {
    std::atomic<ULONG> references{1};
  protected:
    virtual ~Object() = default;
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) noexcept override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(Interface))
            return E_NOINTERFACE;
        *out = static_cast<Interface *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        auto remaining = --references;
        if (!remaining)
            delete this;
        return remaining;
    }
};

// Owned and detached by the advising STA. The worker sees only its COM proxy.
class Notifications final : public Object<ICredentialProviderEvents> {
    ComPtr<ICredentialProviderEvents> events;
    UINT_PTR context;
  public:
    Notifications(ICredentialProviderEvents *events, UINT_PTR context) : events(events), context(context) {}
    void detach() noexcept { events.Reset(); }
    HRESULT STDMETHODCALLTYPE CredentialsChanged(UINT_PTR) noexcept override;
};

using Threads = std::vector<std::shared_ptr<ipc::win::Handle>>;
class Connection {
    ipc::win::Handle stopped;
    ComPtr<IAgileReference> reference;
    Threads previous;
    Lock lock;
    std::shared_ptr<Offer> active;
    bool stopping() const noexcept { return WaitForSingleObject(stopped.get(), 0) == WAIT_OBJECT_0; }
    static DWORD WINAPI run(void *) noexcept;
    void serve(ICredentialProviderEvents *, DWORD);
    Result submit(ICredentialProviderEvents *, std::unique_ptr<Account>);
  public:
    Connection();
    static HRESULT start(Notifications *, Threads &, std::shared_ptr<Connection> &);
    void stop() noexcept;
    std::shared_ptr<Offer> current() noexcept;
};
} // namespace arc::provider
