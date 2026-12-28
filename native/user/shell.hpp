// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "user_files.hpp"
#include <windows.h>
#include <shlobj.h>
#include <functional>
#include <stop_token>

namespace arc::user {
namespace pb = desktoparc::v1;
namespace fs = std::filesystem;
using Fetch = std::function<bool(uint64_t list, uint32_t entry, const fs::path &directory)>;
IDataObject *virtual_files(files::FileList list, fs::path cache, Fetch fetch);
std::wstring wide(std::string_view text);
std::string utf8(const fs::path &path);
fs::path folder(REFKNOWNFOLDERID id);
std::wstring shown(std::string_view name);
std::optional<pb::ApprovalReply> approval(const pb::ApprovalPrompt &, std::stop_token);
class SendTo {
    fs::path directory, shortcut;
  public:
    explicit SendTo(fs::path);
    ~SendTo();
    void update(const fs::path &program, std::string client, uint64_t owner);
};
} // namespace arc::user
