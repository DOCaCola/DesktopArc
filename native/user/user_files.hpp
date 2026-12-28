// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "files.hpp"

namespace arc::user {
// Local paste completions never go to the service. Their IDs belong to the
// application waiting on the signed-in user's clipboard.
struct PasteResult {
    uint64_t request;
    std::string error;
};
using Action = std::variant<desktoparc::v1::UserEvent, PasteResult>;
using Actions = std::vector<Action>;

// Owned by the signed-in user helper. Only the local process supplies
// destination paths. Service commands and local requests run on one thread.
class UserFiles {
    files::fs::path downloads;
    std::unique_ptr<files::Transfers> transfers;
    desktoparc::v1::UserFilePolicy policy;
    std::optional<files::FileList> placed;
    uint64_t receiving_request = 0;
    Actions forward(files::Events events);
    Actions configure(const desktoparc::v1::UserFilePolicy &next);
    Actions share(const desktoparc::v1::ClipboardFiles &files);
    void reset();

  public:
    explicit UserFiles(files::fs::path downloads);
    Actions command(const desktoparc::v1::UserCommand &);
    bool may_send() const { return policy.may_send(); }
    Actions send(const files::Paths &selection);
    const std::optional<files::FileList> &clipboard() const { return placed; }
    Actions request(uint64_t request, uint64_t list, uint32_t entry, files::fs::path cache);
    // Pull at most one file record when the event pipe has capacity.
    Actions produce();
};
} // namespace arc::user
