// SPDX-License-Identifier: MPL-2.0
#include "user_files.hpp"
#include <type_traits>
#include <utility>

namespace arc::user {
using namespace desktoparc::v1;
namespace {
UserEvent report(files::Id id, FileTransferStage stage, std::string text = {}) {
    UserEvent event;
    auto &body = *event.mutable_report();
    body.set_transfer(id.number);
    body.set_sending(!id.receiving);
    body.set_stage(stage);
    body.set_message(std::move(text));
    return event;
}
} // namespace

UserFiles::UserFiles(files::fs::path folder) : downloads(std::move(folder)) {
    if (downloads.empty())
        throw std::invalid_argument("missing download directory");
    reset();
}
void UserFiles::reset() {
    policy.Clear();
    placed.reset();
    receiving_request = 0;
    transfers = std::make_unique<files::Transfers>(files::Policy{
        {}, 0, FILE_REFUSAL_NOT_PERMITTED, "the host has not allowed file transfer for this session"});
}

Actions UserFiles::forward(files::Events events) {
    Actions actions;
    auto handle = [&]<class T>(T &item) {
        if constexpr (std::is_same_v<T, files::FileMessage>) {
            UserEvent message;
            message.set_files(item.SerializeAsString());
            actions.emplace_back(std::move(message));
        } else if constexpr (std::is_same_v<T, files::Progress>) {
            // The service only records starts and terminal outcomes.
        } else if constexpr (std::is_same_v<T, files::Unavailable>) {
            actions.emplace_back(PasteResult{item.request, std::move(item.message)});
        } else if constexpr (std::is_same_v<T, files::Started>) {
            // Outgoing clipboard requests use the peer's ID space.
            if (item.id.receiving)
                receiving_request = item.request;
            auto event = report(item.id, FILE_TRANSFER_STAGE_STARTED);
            event.mutable_report()->set_items(uint32_t(item.names.size()));
            event.mutable_report()->set_total_bytes(item.total);
            actions.emplace_back(std::move(event));
        } else {
            auto stage = FILE_TRANSFER_STAGE_FINISHED;
            std::string error;
            if constexpr (std::is_same_v<T, files::Cancelled>) {
                stage = FILE_TRANSFER_STAGE_CANCELLED;
                error = "the transfer was cancelled";
            } else if constexpr (std::is_same_v<T, files::Failed>) {
                stage = FILE_TRANSFER_STAGE_FAILED;
                error = std::move(item.message);
            }
            if (item.id.receiving && receiving_request)
                actions.emplace_back(PasteResult{std::exchange(receiving_request, 0), error});
            actions.emplace_back(report(item.id, stage, std::move(error)));
        }
    };
    for (auto &item : events)
        std::visit(handle, item);
    return actions;
}

Actions UserFiles::configure(const UserFilePolicy &next) {
    Actions actions;
    bool smaller = next.max_bytes() && (!policy.max_bytes() || next.max_bytes() < policy.max_bytes());
    if ((policy.may_send() && !next.may_send()) || (policy.allowed() && (!next.allowed() || smaller)))
        actions = forward(transfers->close("file permissions changed", true));
    if (!next.allowed() || smaller)
        placed.reset();
    policy = next;
    if (policy.allowed())
        transfers->policy({downloads, policy.max_bytes()});
    else
        transfers->policy({{}, 0, policy.refusal(), policy.message()});
    return actions;
}
Actions UserFiles::send(const files::Paths &selection) {
    if (!policy.may_send())
        throw std::invalid_argument("no connected client may receive files");
    return forward(transfers->send(selection));
}
Actions UserFiles::share(const ClipboardFiles &copied) {
    transfers->stop_sharing();
    if (!policy.may_send() || copied.paths().empty())
        return {};
    files::Paths selection;
    for (auto &path : copied.paths())
        selection.emplace_back(std::u8string(path.begin(), path.end()));
    auto shared = transfers->share(selection);
    if (shared.list.ByteSizeLong() > max_channel_message) {
        transfers->stop_sharing();
        throw std::length_error("clipboard file list exceeds message limit");
    }
    UserEvent event;
    auto &body = *event.mutable_shared_files();
    body.set_copy(copied.copy());
    body.set_list(shared.list.SerializeAsString());
    for (auto &name : files::clipboard_roots(shared.list)) {
        if (!body.names().empty())
            body.mutable_names()->push_back('\n');
        body.mutable_names()->append(name);
    }
    return {std::move(event)};
}

Actions UserFiles::request(uint64_t request, uint64_t list, uint32_t entry, files::fs::path cache) {
    if (!placed || placed->list() != list || entry >= uint32_t(placed->entries_size()))
        return {PasteResult{request, "the clipboard entry is unavailable"}};
    return forward(transfers->request(request, *placed, std::span(&entry, 1), std::move(cache)));
}
Actions UserFiles::command(const UserCommand &message) {
    switch (message.body_case()) {
    case UserCommand::kFilePolicy:
        return configure(message.file_policy());
    case UserCommand::kFiles:
        return forward(transfers->receive(message.files()));
    case UserCommand::kShareFiles:
        return share(message.share_files());
    case UserCommand::kPlaceClientFiles: {
        placed.reset();
        if (!policy.allowed())
            return {};
        files::FileList list;
        auto &data = message.place_client_files();
        if (data.size() > max_channel_message || !list.ParseFromString(data))
            throw std::invalid_argument("invalid clipboard file list");
        files::clipboard_roots(list);
        if (!policy.max_bytes() || list.total_size() <= policy.max_bytes())
            placed.emplace(std::move(list));
        return {};
    }
    case UserCommand::kCancelFiles:
        placed.reset();
        return forward(transfers->close(message.cancel_files(), true));
    case UserCommand::kSessionEnded:
    case UserCommand::kShutdown: {
        auto actions = forward(transfers->close("connection lost", false));
        reset();
        return actions;
    }
    default:
        throw std::invalid_argument("expected a file command");
    }
}
Actions UserFiles::produce() {
    return forward(transfers->produce());
}
} // namespace arc::user
