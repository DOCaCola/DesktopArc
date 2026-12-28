// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <windows.h>
#include <winternl.h>

// From d3dkmthk.h of the Windows SDK. gdi32.dll exports the functions.
extern "C" {
struct KmtOpenAdapter {
    LUID luid;
    UINT adapter;
};
struct KmtQueryAdapter {
    UINT adapter;
    int type;
    void *data;
    UINT size;
};
struct KmtCloseAdapter {
    UINT adapter;
};
NTSTATUS WINAPI D3DKMTOpenAdapterFromLuid(KmtOpenAdapter *);
NTSTATUS WINAPI D3DKMTQueryAdapterInfo(const KmtQueryAdapter *);
NTSTATUS WINAPI D3DKMTCloseAdapter(const KmtCloseAdapter *);
}
