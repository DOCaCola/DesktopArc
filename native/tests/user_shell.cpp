// SPDX-License-Identifier: MPL-2.0
#include "shell.hpp"
#include "temp.hpp"
#include <iostream>
#include <wrl/client.h>
using namespace arc::user;
void check(bool value, const char *why) {
    if (!value)
        throw std::runtime_error(why);
}
void test() {
    check(FindResourceW(nullptr, MAKEINTRESOURCEW(1), RT_MANIFEST), "missing helper manifest");
    check(shown("A\nB\tC") == L"ABC" && shown(std::string(100, 'a')).size() == 64, "unsafe labels");
    pb::ApprovalPrompt prompt;
    prompt.set_seconds(5);
    std::stop_source stop;
    stop.request_stop();
    check(!approval(prompt, stop.get_token()), "cancelled dialog answered");
    check(!approval({}, {}), "expired dialog answered");
    arc::test::Temp temp;
    auto stale = temp.root / "Old (DesktopArc).lnk", unrelated = temp.root / "Other.lnk";
    std::ofstream(stale) << "old";
    std::ofstream(unrelated) << "keep";
    SendTo menu(temp.root);
    check(!fs::exists(stale) && fs::exists(unrelated), "stale menu cleanup");
    auto program = temp.root / "arc-user.exe";
    std::ofstream(program) << "test";
    SendTo unavailable(program);
    unavailable.update(program, "Peer", 19);
    {
        std::ofstream(stale) << "locked";
        auto lock = CreateFileW(stale.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        check(lock != INVALID_HANDLE_VALUE, "cannot lock old link");
        SendTo locked(temp.root);
        locked.update(program, "Peer", 20);
        CloseHandle(lock);
        check(fs::exists(stale) && !fs::exists(temp.root / "Peer (DesktopArc).lnk"), "locked Send To entry");
        fs::remove(stale);
    }
    menu.update(program, "Laptop", 21);
    auto path = temp.root / "Laptop (DesktopArc).lnk";
    check(fs::exists(path), "shortcut missing");
    menu.update(program, {}, 0);
    check(!fs::exists(path), "shortcut persisted after revocation");
    pb::FileList list;
    list.set_list(52);
    auto dir = list.add_entries();
    dir->set_path("folder");
    dir->set_directory(true);
    auto file = list.add_entries();
    file->set_path("folder/test.txt");
    file->set_size(3);
    list.set_total_size(3);
    unsigned calls = 0;
    Microsoft::WRL::ComPtr<IDataObject> object;
    object.Attach(virtual_files(list, temp.root, [&](uint64_t id, uint32_t entry, auto &cache) {
        ++calls;
        if (id != 52 || entry != 1)
            return false;
        fs::create_directory(cache / "folder");
        std::ofstream(cache / "folder/test.txt") << "123";
        return true;
    }));
    FORMATETC fmt{CLIPFORMAT(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW)), nullptr, DVASPECT_CONTENT,
                  -1, TYMED_HGLOBAL};
    STGMEDIUM data{};
    check(SUCCEEDED(object->GetData(&fmt, &data)), "read descriptor");
    auto group = static_cast<FILEGROUPDESCRIPTORW *>(GlobalLock(data.hGlobal));
    check(group && group->cItems == 2 && group->fgd[1].nFileSizeLow == 3 &&
          std::wstring(group->fgd[1].cFileName) == (fs::path("folder") / "test.txt").native(), "descriptor");
    GlobalUnlock(data.hGlobal);
    ReleaseStgMedium(&data);
    fmt = {CLIPFORMAT(RegisterClipboardFormatW(CFSTR_FILECONTENTS)), nullptr, DVASPECT_CONTENT, 0, TYMED_ISTREAM};
    check(object->GetData(&fmt, &data) == DV_E_LINDEX && !calls, "eager fetch");
    fmt.lindex = 1;
    for (unsigned i = 0; i < 2; ++i) {
        check(SUCCEEDED(object->GetData(&fmt, &data)), "paste stream");
        char bytes[3]{};
        ULONG read = 0;
        check(data.pstm->Read(bytes, 3, &read) == S_OK && read == 3 && std::string(bytes, 3) == "123", "contents");
        ReleaseStgMedium(&data);
    }
    check(calls == 1, "duplicate fetch");
}
int main() {
    if (FAILED(OleInitialize(nullptr)))
        return 2;
    try {
        test();
    } catch (const std::exception &error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
    OleUninitialize();
}
