// SPDX-License-Identifier: MPL-2.0
#include "virtual_driver.hpp"
#include "state_file.hpp"
#include "win_pipe.hpp"
#include <aclapi.h>
#include <cfgmgr32.h>
#include <cstring>
#include <devguid.h>
#include <setupapi.h>
#include <newdev.h>

namespace arc::host {
namespace fs = std::filesystem;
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
        throw std::runtime_error("expected a regular directory for virtual display settings");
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

ipc::win::Handle open_settings(const fs::path &directory, DWORD access) {
    return ipc::win::own(CreateFileW(directory.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES | access,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr),
                         "open virtual display settings directory");
}
bool ensure_settings(const fs::path &directory) {
    // The driver runs in a host process of the LocalService account.
    PSECURITY_DESCRIPTOR raw;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;LS)", SDDL_REVISION_1, &raw, nullptr),
          "create virtual display settings permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof security, raw, FALSE};
    if (!CreateDirectoryW(directory.c_str(), &security) && GetLastError() != ERROR_ALREADY_EXISTS)
        fail("create virtual display settings directory");
    return protected_directory(open_settings(directory, 0).get());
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
void VirtualDriver::create_node() {
    Device entry;
    entry.info.cbSize = sizeof(SP_DEVINFO_DATA);
    check(SetupDiCreateDeviceInfoW(entry.devices, L"Display", &GUID_DEVCLASS_DISPLAY, nullptr, nullptr,
                                   DICD_GENERATE_ID, &entry.info), "create virtual display device");
    wchar_t ids[std::size(hardware) + 1]{};
    std::copy_n(hardware, std::size(hardware), ids);
    check(SetupDiSetDeviceRegistryPropertyW(entry.devices, &entry.info, SPDRP_HARDWAREID,
                                            reinterpret_cast<const BYTE *>(ids), sizeof ids),
          "set virtual display hardware ID");
    check(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, entry.devices, &entry.info), "register virtual display");
}
void VirtualDriver::update(const fs::path &inf) {
    // llvm-mingw has no ARM64 import library for newdev. Only the installer
    // needs it, and only while binding a new or upgraded device.
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> library(
        LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    check(bool(library), "load Windows driver installer");
    auto update = reinterpret_cast<decltype(&UpdateDriverForPlugAndPlayDevicesW)>(
        GetProcAddress(library.get(), "UpdateDriverForPlugAndPlayDevicesW"));
    check(update != nullptr, "locate Windows driver update function");
    BOOL reboot = FALSE;
    check(update(nullptr, hardware, inf.c_str(), INSTALLFLAG_FORCE | INSTALLFLAG_NONINTERACTIVE, &reboot),
          "bind virtual display driver");
    if (reboot)
        throw std::runtime_error("virtual display driver requires a restart");
}
void VirtualDriver::remove_node() {
    check(SetupDiCallClassInstaller(DIF_REMOVE, device->devices, &device->info), "remove virtual display");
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
fs::path VirtualDriver::install_settings(const fs::path &directory) {
    if (ensure_settings(directory))
        return {};

    // Recheck the directory on the handle we rename. Never follow links,
    // copy untrusted files into the new directory or replace a prior backup.
    auto folder = open_settings(directory, DELETE);
    if (protected_directory(folder.get()))
        return {};
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    auto stamp = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    auto backup = directory;
    backup += L".previous-" + std::to_wstring(stamp);
    auto bytes = DWORD(backup.native().size() * sizeof(wchar_t));
    auto length = DWORD(sizeof(FILE_RENAME_INFO) + bytes);
    auto buffer = std::make_unique<std::byte[]>(length);
    auto &rename = *reinterpret_cast<FILE_RENAME_INFO *>(buffer.get());
    rename.ReplaceIfExists = FALSE;
    rename.RootDirectory = nullptr;
    rename.FileNameLength = bytes;
    std::memcpy(rename.FileName, backup.c_str(), bytes);
    check(SetFileInformationByHandle(folder.get(), FileRenameInfo, &rename, length),
          "move old virtual display settings directory aside");
    folder.reset();
    prepare_settings(directory);
    return backup;
}
void VirtualDriver::prepare_settings(const fs::path &directory) {
    if (!ensure_settings(directory))
        throw std::runtime_error("unprotected virtual display settings directory. Stop the host and run install");
}
void VirtualDriver::write_settings(const std::filesystem::path &directory, const display::VirtualCatalog &catalog) {
    state::publish(directory / L"vdd_settings.xml", catalog.settings_xml());
}
void VirtualDriver::start(const display::VirtualCatalog &catalog) {
    // The driver reads this fixed directory when the adapter starts.
    prepare_settings(settings_directory);
    write_settings(settings_directory, catalog);
    stop();
    device->state(DICS_ENABLE);
}
void VirtualDriver::stop() {
    if (!disabled())
        device->state(DICS_DISABLE);
}
} // namespace arc::host
