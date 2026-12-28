// SPDX-License-Identifier: MPL-2.0
#include "user_files.hpp"
#include "temp.hpp"
#include <deque>
#include <iostream>

namespace {
using namespace arc::user;
using namespace desktoparc::v1;
using arc::test::read;
namespace fs = std::filesystem;
void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
UserCommand policy(bool send, bool receive, uint64_t limit = 0) {
    UserCommand command;
    auto &rule = *command.mutable_file_policy();
    rule.set_allowed(receive);
    rule.set_max_bytes(limit);
    rule.set_may_send(send);
    rule.set_refusal(FILE_REFUSAL_OFF);
    rule.set_message("off");
    return command;
}
struct End {
    UserFiles helper;
    std::deque<std::string> wire;
    std::vector<FileTransferReport> reports;
    std::vector<PasteResult> replies;
    explicit End(const fs::path &root) : helper(root) {}
    void submit(Actions actions) {
        for (auto &action : actions) {
            if (auto local = std::get_if<PasteResult>(&action)) {
                replies.push_back(*local);
                continue;
            }
            UserEvent event;
            check(event.ParseFromString(std::get<UserEvent>(action).SerializeAsString()), "user event");
            if (event.has_report())
                reports.push_back(event.report());
            else {
                check(event.has_files(), "unexpected event");
                UserCommand command;
                command.set_files(event.files());
                wire.push_back(command.SerializeAsString());
            }
        }
    }
    void apply(const UserCommand &command) { submit(helper.command(command)); }
    bool step(End &other) {
        if (wire.empty())
            submit(helper.produce());
        if (wire.empty())
            return false;
        UserCommand command;
        check(command.ParseFromString(wire.front()), "user command");
        wire.pop_front();
        other.apply(command);
        return true;
    }
};
void drain(End &a, End &b) {
    while (a.step(b) || b.step(a)) {
    }
}
void session() {
    arc::test::Temp temp;
    auto source = temp.root / "source", dest = temp.root / "received";
    std::string bytes(arc::files::window + 7, 'x');
    std::ofstream(source, std::ios::binary) << bytes;
    End a(temp.root / "local"), b(dest);
    try {
        a.helper.send({source});
        check(false, "send before policy");
    } catch (const std::invalid_argument &) {
    }
    a.apply(policy(true, false));
    a.submit(a.helper.send({source}));
    drain(a, b);
    check(!fs::exists(dest) && a.reports.back().stage() == FILE_TRANSFER_STAGE_FAILED,
          "receive before policy");
    b.apply(policy(false, true, 3));
    a.submit(a.helper.send({source}));
    drain(a, b);
    check(!fs::exists(dest) && a.reports.back().stage() == FILE_TRANSFER_STAGE_FAILED, "receive limit");
    b.apply(policy(false, true));
    a.submit(a.helper.send({source}));
    check(a.step(b) && b.step(a) && a.step(b) && !fs::is_empty(dest), "first chunk");
    b.apply(policy(false, false));
    check(fs::is_empty(dest), "partial after revocation");
    drain(b, a);
    check(a.reports.back().stage() == FILE_TRANSFER_STAGE_FAILED, "sender kept sending");
    b.apply(policy(false, true));
    a.submit(a.helper.send({source}));
    drain(a, b);
    auto &start = b.reports.at(b.reports.size() - 2);
    check(start.stage() == FILE_TRANSFER_STAGE_STARTED && start.items() == 1 &&
              start.total_bytes() == bytes.size() && start.message().empty() && !start.sending(),
          "receiver audit");
    check(a.reports.back().sending() && a.reports.back().stage() == FILE_TRANSFER_STAGE_FINISHED &&
              b.reports.back().stage() == FILE_TRANSFER_STAGE_FINISHED && read(dest / "source") == bytes,
          "full transfer");
    a.submit(a.helper.send({source}));
    check(a.step(b) && b.step(a) && a.step(b), "started before disconnect");
    UserCommand lost;
    lost.set_session_ended(true);
    a.apply(lost);
    b.apply(lost);
    check(a.wire.empty() && b.wire.empty() && std::ranges::distance(fs::directory_iterator(dest)) == 1,
          "session cleanup");
    a.apply(policy(true, false));
    a.submit(a.helper.send({source}));
    drain(a, b);
    check(a.reports.back().transfer() == 1 && a.reports.back().stage() == FILE_TRANSFER_STAGE_FAILED,
          "session reset");
}
void clipboard() {
    arc::test::Temp temp;
    End a(temp.root / "a"), b(temp.root / "b");
    auto source = temp.root / "document", cache = temp.root / "cache";
    std::ofstream(source, std::ios::binary) << "paste";
    UserCommand copy;
    copy.mutable_share_files()->set_copy(42);
    auto path = source.u8string();
    copy.mutable_share_files()->add_paths(std::string(path.begin(), path.end()));
    check(a.helper.command(copy).empty(), "shared before permission");
    a.apply(policy(true, false));
    auto shared = a.helper.command(copy);
    auto &event = std::get<UserEvent>(shared.at(0)).shared_files();
    check(event.copy() == 42 && event.names() == "document", "clipboard metadata");
    UserCommand place;
    place.set_place_client_files(event.list());
    b.apply(policy(false, true, 4));
    b.apply(place);
    check(!b.helper.clipboard(), "oversized clipboard offer");
    b.apply(policy(false, true));
    b.apply(place);
    auto list = b.helper.clipboard().value().list();
    b.submit(b.helper.request(7, list, 0, cache));
    drain(b, a);
    check(b.replies.size() == 1 && b.replies[0].request == 7 && b.replies[0].error.empty() &&
              read(cache / "document") == "paste" && a.replies.empty(),
          "paste completion");
    UserCommand changed;
    changed.mutable_share_files();
    a.apply(changed);
    b.submit(b.helper.request(10, list, 0, temp.root / "replaced"));
    drain(b, a);
    check(b.replies.size() == 2 && b.replies.back().request == 10 && !b.replies.back().error.empty(),
          "a replaced clipboard still served files");
    b.replies.pop_back();
    auto again = a.helper.command(copy);
    place.set_place_client_files(std::get<UserEvent>(again.at(0)).shared_files().list());
    b.apply(place);
    list = b.helper.clipboard()->list();
    b.submit(b.helper.request(8, list, 0, temp.root / "second"));
    a.apply(policy(false, false));
    drain(b, a);
    check(b.replies.size() == 2 && b.replies[1].request == 8 && !b.replies[1].error.empty(),
          "stale clipboard request");
    b.submit(b.helper.request(9, list, 0, temp.root / "third"));
    UserCommand cancel;
    cancel.set_cancel_files("control changed");
    b.apply(cancel);
    drain(b, a);
    check(!b.helper.clipboard() && b.replies.size() == 3 && b.replies[2].request == 9 &&
              !b.replies[2].error.empty(),
          "paste cancellation must complete once");
}
} // namespace
int main() try {
    session();
    clipboard();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
