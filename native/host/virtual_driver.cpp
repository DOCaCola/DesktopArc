// SPDX-License-Identifier: MPL-2.0
#include "virtual_driver.hpp"
#include "state_file.hpp"
#include "win_pipe.hpp"
#include <aclapi.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <setupapi.h>

namespace arc::host {
using ipc::win::check;
using ipc::win::fail;
namespace {
constexpr wchar_t hardware[] = LR"(Root\MttVDD)";

bool is_virtual_driver(HDEVINFO devices, SP_DEVINFO_DATA &info) {
    DWORD bytes = 0, type = 0;
    SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_HARDWAREID, &type, nullptr, 0, &bytes);
    auto error = GetLastError();
    if (error == ERROR_INVALID_DATA)
        return false;
    if (error != ERROR_INSUFFICIENT_BUFFER)
        fail("measure display hardware IDs", error);
    std::vector<wchar_t> ids(bytes / sizeof(wchar_t) + 2);
    check(SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_HARDWAREID, &type,
                                            reinterpret_cast<BYTE *>(ids.data()), bytes, nullptr),
          "read display hardware IDs");
    if (type != REG_MULTI_SZ)
        return false;
    for (auto id = ids.data(); *id; id += std::wcslen(id) + 1)
        if (CompareStringOrdinal(id, -1, hardware, -1, TRUE) == CSTR_EQUAL)
            return true;
    return false;
}

// True when only SYSTEM and Administrators can change the directory. Whoever
// can add an entry could redirect the settings file to another place.
bool protected_directory(HANDLE folder) {
    BY_HANDLE_FILE_INFORMATION info;
    check(GetFileInformationByHandle(folder, &info), "check virtual display settings directory");
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return false;
    PSECURITY_DESCRIPTOR raw;
    PACL acl;
    PSID owner;
    auto error = GetSecurityInfo(folder, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION,
                                 &owner, nullptr, &acl, nullptr, &raw);
    if (error)
        fail("read virtual display settings permissions", error);
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    auto trusted = [](PSID sid) {
        return IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
    };
    if (!trusted(owner) || !acl)
        return false;
    constexpr DWORD reading = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE | GENERIC_READ | GENERIC_EXECUTE;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void *entry;
        check(GetAce(acl, i, &entry), "inspect virtual display settings permissions");
        auto ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
        if (ace->Header.AceType == ACCESS_DENIED_ACE_TYPE)
            continue;
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || (ace->Mask & ~reading && !trusted(&ace->SidStart)))
            return false;
    }
    return true;
}
} // namespace

struct VirtualDriver::Device {
    HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
    SP_DEVINFO_DATA info{};
    std::wstring instance;

    Device() {
        if (devices == INVALID_HANDLE_VALUE)
            fail("list display adapters");
    }
    ~Device() { SetupDiDestroyDeviceInfoList(devices); }

    void state(DWORD change) {
        SP_PROPCHANGE_PARAMS params{};
        params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        params.StateChange = change;
        params.Scope = DICS_FLAG_GLOBAL;
        check(SetupDiSetClassInstallParamsW(devices, &info, &params.ClassInstallHeader, sizeof(params)),
              "prepare virtual adapter state change");
        check(SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, devices, &info), "change virtual adapter state");
    }
};

VirtualDriver::VirtualDriver(std::unique_ptr<Device> value) : device(std::move(value)) {}
VirtualDriver::~VirtualDriver() = default;
std::unique_ptr<VirtualDriver> VirtualDriver::find() {
    auto entry = std::make_unique<Device>();
    entry->info.cbSize = sizeof(SP_DEVINFO_DATA);
    for (DWORD i = 0; ; ++i) {
        if (!SetupDiEnumDeviceInfo(entry->devices, i, &entry->info)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS)
                return {};
            fail("enumerate display adapters");
        }
        if (!is_virtual_driver(entry->devices, entry->info))
            continue;
        wchar_t instance[MAX_DEVICE_ID_LEN];
        check(SetupDiGetDeviceInstanceIdW(entry->devices, &entry->info, instance, MAX_DEVICE_ID_LEN, nullptr),
              "read virtual adapter identity");
        entry->instance = instance;
        return std::unique_ptr<VirtualDriver>(new VirtualDriver(std::move(entry)));
    }
}
const std::wstring &VirtualDriver::instance_id() const {
    return device->instance;
}
bool VirtualDriver::disabled() const {
    ULONG status = 0, problem = 0;
    auto result = CM_Get_DevNode_Status(&status, &problem, device->info.DevInst, 0);
    if (result != CR_SUCCESS)
        fail("read virtual adapter state", CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE));
    return (status & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED;
}
void VirtualDriver::prepare_settings(const std::filesystem::path &directory) {
    // The driver runs in a host process of the LocalService account.
    PSECURITY_DESCRIPTOR raw;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;LS)", SDDL_REVISION_1, &raw, nullptr),
          "create virtual display settings permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof security, raw, FALSE};
    if (!CreateDirectoryW(directory.c_str(), &security) && GetLastError() != ERROR_ALREADY_EXISTS)
        fail("create virtual display settings directory");
    auto folder = ipc::win::own(CreateFileW(directory.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr), "open virtual display settings directory");
    if (!protected_directory(folder.get()))
        throw std::runtime_error("the virtual display settings directory can be changed by accounts other than "
                                 "SYSTEM and Administrators. Rename or remove it, and the host creates a new one");
}
void VirtualDriver::write_settings(const std::filesystem::path &directory, const display::VirtualCatalog &catalog) {
    state::publish(directory / L"vdd_settings.xml", catalog.settings_xml());
}
void VirtualDriver::start(const display::VirtualCatalog &catalog) {
    // The driver reads this fixed directory when the adapter starts.
    const std::filesystem::path directory = LR"(C:\VirtualDisplayDriver)";
    prepare_settings(directory);
    write_settings(directory, catalog);
    stop();
    device->state(DICS_ENABLE);
}
void VirtualDriver::stop() {
    if (!disabled())
        device->state(DICS_DISABLE);
}
} // namespace arc::host
