// SPDX-License-Identifier: MPL-2.0
#include "auth.hpp"
#include "log.hpp"
#include "win_pipe.hpp"
#include <vector>

namespace arc::host {
namespace {
using namespace arc::ipc::win;
const Failure rejected{pb::SIGN_IN_FAILURE_WRONG_CREDENTIALS, "Windows refused the sign-in."};
const Failure unavailable{pb::SIGN_IN_FAILURE_HOST_ERROR, "Windows could not verify the account."};
std::wstring wide(std::string_view text) {
    auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0);
    check(length > 0, "decode Windows account");
    std::wstring out(size_t(length), 0);
    check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), out.data(), length),
          "convert Windows account");
    return out;
}
bool administrator(HANDLE token) {
    DWORD bytes = 0;
    GetTokenInformation(token, TokenGroups, nullptr, 0, &bytes);
    std::vector<uint64_t> buffer((bytes + 7) / 8);
    check(GetTokenInformation(token, TokenGroups, buffer.data(), bytes, &bytes), "read Windows account groups");
    auto groups = reinterpret_cast<const TOKEN_GROUPS *>(buffer.data());
    // A filtered administrator token still lists Administrators as deny-only.
    for (DWORD i = 0; i < groups->GroupCount; ++i)
        if (IsWellKnownSid(groups->Groups[i].Sid, WinBuiltinAdministratorsSid))
            return true;
    return false;
}
} // namespace

std::optional<AccountName> split_account(std::string_view name) {
    constexpr auto space = " \t\r\n";
    auto start = name.find_first_not_of(space);
    if (start == name.npos || name.find(char(0)) != name.npos)
        return {};
    name = name.substr(start, name.find_last_not_of(space) + 1 - start);
    AccountName result{std::string(name), std::string(name), {}};
    if (auto split = name.find(char(92)); split != name.npos) {
        if (!split || split + 1 == name.size() || name.find(char(92), split + 1) != name.npos)
            return {};
        result.domain = name.substr(0, split);
        result.user = name.substr(split + 1);
    } else if (name.find('@') == name.npos)
        result.domain = ".";
    return result;
}
Failure windows_failure(uint32_t error) {
    // The client receives only a generic reason. Keep account data out of diagnostics.
    log::write(log::Level::Info, "Windows refused account sign-in, error " + std::to_string(error));
    switch (error) {
    case ERROR_PASSWORD_EXPIRED:
    case ERROR_PASSWORD_MUST_CHANGE:
        return {pb::SIGN_IN_FAILURE_PASSWORD_CHANGE_REQUIRED, "Change the Windows password on the host."};
    case ERROR_LOGON_FAILURE:
    case ERROR_ACCOUNT_RESTRICTION:
    case ERROR_ACCOUNT_DISABLED:
    case ERROR_ACCOUNT_EXPIRED:
    case ERROR_ACCOUNT_LOCKED_OUT:
    case ERROR_LOGON_TYPE_NOT_GRANTED:
    case ERROR_INVALID_LOGON_HOURS:
    case ERROR_INVALID_WORKSTATION:
    case ERROR_NO_SUCH_USER:
    case ERROR_WRONG_PASSWORD:
        return rejected;
    default:
        return unavailable;
    }
}
std::variant<Account, Failure> windows_account(std::string_view name, std::string_view password) {
    auto parsed = split_account(name);
    if (!parsed || password.find(char(0)) != password.npos)
        return rejected;
    if (password.empty())
        return Failure{pb::SIGN_IN_FAILURE_EMPTY_PASSWORD, "A Windows password is required."};
    try {
        auto user = wide(parsed->user);
        auto domain = parsed->domain ? wide(*parsed->domain) : std::wstring{};
        auto secret = wide(password);
        HANDLE raw;
        auto success = LogonUserW(user.c_str(), parsed->domain ? domain.c_str() : nullptr, secret.c_str(),
                                  LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &raw);
        auto error = GetLastError();
        SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
        if (!success)
            return windows_failure(error);
        Handle token(raw);
        return Account{parsed->full, administrator(token.get()) ? pb::ROLE_OWNER : pb::ROLE_CONTROLLER};
    } catch (const std::system_error &error) {
        log::write(log::Level::Warning, "Windows account verification failed, error " +
                                            std::to_string(error.code().value()));
        return unavailable;
    }
}
} // namespace arc::host
