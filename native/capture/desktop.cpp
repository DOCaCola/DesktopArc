// SPDX-License-Identifier: MPL-2.0
#include "desktop.hpp"
#include <memory>
#include <system_error>
#include <windows.h>

namespace arc::capture {
namespace {
struct Close {
    using pointer = HDESK;
    void operator()(HDESK desktop) const { CloseDesktop(desktop); }
};
using Handle = std::unique_ptr<HDESK, Close>;

void check(BOOL result, const char *operation) {
    if (!result)
        throw std::system_error(GetLastError(), std::system_category(), operation);
}
Handle open(ACCESS_MASK access) {
    Handle desktop(OpenInputDesktop(0, FALSE, access));
    check(bool(desktop), "open the input desktop");
    return desktop;
}
Desktop describe(HDESK desktop) {
    WCHAR name[256]{};
    DWORD size;
    check(GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &size), "read the desktop name");
    return {name};
}
} // namespace

bool Desktop::secure() const {
    return _wcsicmp(name.c_str(), L"Default") != 0;
}
Desktop input_desktop() {
    return describe(open(DESKTOP_READOBJECTS).get());
}
Desktop attach_to_input_desktop() {
    // A desktop closes only once no thread uses it.
    static thread_local Handle attached;
    auto desktop = open(GENERIC_ALL);
    check(SetThreadDesktop(desktop.get()), "attach to the input desktop");
    attached = std::move(desktop);
    return describe(attached.get());
}
} // namespace arc::capture
