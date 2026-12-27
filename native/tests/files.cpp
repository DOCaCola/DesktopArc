// SPDX-License-Identifier: MPL-2.0
#include "files.hpp"
#include "temp.hpp"
#include <fstream>
#include <iostream>
#include <deque>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif

namespace {
using namespace arc::files;
using namespace desktoparc::v1;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
using arc::test::read;
using arc::test::Temp;
void paths() {
    require(check_path("Album/foto.jpg") == Names{"Album", "foto.jpg"}, "relative");
    for (std::string path : {"", "/a", "a//b", "a/../b", "./x", "a/", "COM2.txt", "lpt³", "x/Con .jpg", "Nul",
                             "a.", "b ", "a\\b", "x:a", "a*", "a\x01", "\xc0\x80", "\xed\xa0\x80"}) {
        bool failed = false;
        try {
            check_path(path);
        } catch (const std::invalid_argument &) {
            failed = true;
        }
        require(failed, "invalid transfer name");
    }
    std::string long_name(253, 'a');
    long_name += "📷";
    check_path(long_name);
    bool failed = false;
    try {
        check_path(long_name + "x");
    } catch (const std::invalid_argument &) {
        failed = true;
    }
    require(failed, "UTF-16 length");
    require(portable_name("nul.txt") == "nul_.txt" && portable_name("a:b. ") == "a_b" &&
                portable_name("..") == "_",
            "portable names");
    require(numbered("a.b.c", 2) == "a.b (2).c" && numbered(".hidden", 3) == ".hidden (3)", "extension");
}
struct Pair {
    Transfers tx, rx;
    std::deque<std::pair<bool, FileMessage>> wire;
    std::vector<Event> log;
    size_t max_bytes = 0;
    explicit Pair(const fs::path &folder) : rx(Policy{folder}) {}
    void submit(bool from_sender, Events events) {
        size_t bytes = 0;
        for (auto &e : events) {
            if (auto m = std::get_if<FileMessage>(&e)) {
                if (m->has_chunk()) {
                    require(m->chunk().data().size() <= chunk_size, "chunk length");
                    bytes += m->chunk().data().size();
                }
                wire.emplace_back(from_sender, std::move(*m));
            } else
                log.emplace_back(std::move(e));
        }
        max_bytes = std::max(max_bytes, bytes);
    }
    void step() {
        auto [sending, message] = std::move(wire.front());
        wire.pop_front();
        auto &target = sending ? rx : tx;
        auto events = target.receive(message.SerializeAsString());
        for (;;) {
            auto batch = target.produce();
            if (batch.empty())
                break;
            require(std::ranges::count_if(batch,
                                          [](const auto &event) {
                                              auto m = std::get_if<FileMessage>(&event);
                                              return m && (m->has_chunk() || m->has_entry_done());
                                          }) <= 1,
                    "read ahead");
            for (auto &event : batch)
                events.push_back(std::move(event));
        }
        submit(!sending, std::move(events));
    }
    void flush() {
        while (!wire.empty())
            step();
    }
    template <class T> size_t count() const {
        return std::ranges::count_if(log, [](auto &e) { return std::holds_alternative<T>(e); });
    }
};
void link_directory(const fs::path &target, const fs::path &link) {
#ifdef _WIN32
    // A local junction exercises reparse handling without symlink privileges.
    fs::create_directory(link);
    struct Junction {
        DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
        WORD length, reserved = 0;
        WORD target_offset = 0, target_length, label_offset, label_length;
        wchar_t paths[4096]{};
    } data;
    auto label = target.native();
    auto substitute = L"\\??\\" + label;
    require(substitute.size() + label.size() + 2 <= std::size(data.paths), "junction path length");
    data.target_length = WORD(substitute.size() * sizeof(wchar_t));
    data.label_offset = data.target_length + sizeof(wchar_t);
    data.label_length = WORD(label.size() * sizeof(wchar_t));
    data.length = WORD(8 + data.label_offset + data.label_length + sizeof(wchar_t));
    substitute.copy(data.paths, substitute.size());
    label.copy(data.paths + substitute.size() + 1, label.size());
    auto folder = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    require(folder != INVALID_HANDLE_VALUE, "open junction");
    DWORD count;
    auto ok = DeviceIoControl(folder, FSCTL_SET_REPARSE_POINT, &data, 8 + data.length, nullptr, 0, &count, nullptr);
    CloseHandle(folder);
    require(ok, "create junction");
#else
    fs::create_directory_symlink(target, link);
#endif
}
void transfer() {
    Temp tmp;
    auto folder = tmp.root / "in", album = tmp.root / "Album";
    fs::create_directories(album / "empty");
    fs::create_directories(folder / "Album");
    std::string bytes(window + ack_interval + 15, 'x');
    for (size_t i = 0; i < bytes.size(); i += 153)
        bytes[i] = char(i % 253);
    std::ofstream(album / "a.txt", std::ios::binary) << bytes;
#ifdef _WIN32
    auto another = album / "a_b";
    std::ofstream(album / "nul_") << "";
#else
    auto another = album / "a:b";
    std::ofstream(album / "nul") << "";
#endif
    std::ofstream(another) << "second";
    fs::create_directory(tmp.root / "outside");
    std::ofstream(tmp.root / "outside" / "secret") << "unshared";
    link_directory(tmp.root / "outside", album / "ref");
    Names skipped{"Album/ref"};
#ifndef _WIN32
    fs::create_symlink(album / "a.txt", album / "soft");
    skipped.emplace_back("Album/soft");
#endif
    Pair p(folder);
    auto events = p.tx.send({album});
    require(std::get<Started>(events.front()).skipped == skipped, "skip symlink");
    p.submit(true, std::move(events));
    p.submit(true, p.tx.send({another}));
    require(p.wire.size() == 1, "only front offered");
    require(p.tx.active() && !p.rx.active(), "outgoing file");
    p.step();
    require(p.rx.active(), "incoming file");
    p.flush();
    require(!p.tx.active() && !p.rx.active(), "both transfers finished");
    require(p.count<Finished>() == 4 && p.count<Failed>() == 0 && p.max_bytes == window, "queue and window");
    auto output = folder / "Album (2)";
    require(read(output / "a.txt") == bytes && read(output / "a_b") == "second" &&
                read(output / "nul_").empty() && fs::is_directory(output / "empty") &&
                fs::is_empty(folder / "Album") && read(folder / "a_b") == "second",
            "exact contents");
}
void failures() {
    Temp tmp;
    auto folder = tmp.root / "in", source = tmp.root / "data";
    std::ofstream(source) << std::string(90000, 'a');
    for (auto policy : {Policy{}, Policy{folder, 200}}) {
        Pair p(folder);
        p.rx.policy(policy);
        p.submit(true, p.tx.send({source}));
        p.step();
        auto &refuse = p.wire.front().second.refuse();
        require(refuse.reason() == (policy.max_bytes ? FILE_REFUSAL_TOO_LARGE : FILE_REFUSAL_OFF),
                "refusal reason");
        p.flush();
        require(p.count<Failed>() == 1 && !fs::exists(folder), "refusal");
    }
    for (int test = 0; test < 5; test++) {
        Pair p(folder);
        p.submit(true, p.tx.send({source}));
        p.step();
        p.step();
        p.step();
        require(!fs::is_empty(folder), "partial created");
        if (test == 0)
            p.submit(false, p.rx.cancel({1, true}));
        if (test == 1)
            p.wire.front().second.mutable_chunk()->set_offset(UINT64_MAX);
        if (test == 2)
            p.wire.back().second.mutable_entry_done()->set_sha256("wrong");
        if (test == 3) {
            p.submit(false, p.rx.close("lost", false));
            p.submit(true, p.tx.close("lost", false));
            p.wire.clear();
        }
        if (test == 4)
            p.submit(true, p.tx.cancel({1, false}));
        p.flush();
        if (test != 4)
            require(fs::is_empty(folder), "partial cleanup");
        if (test == 4)
            fs::remove(folder / "data");
        require(p.count<Failed>() + p.count<Cancelled>() >= 1, "failure notification");
    }
    Pair p(folder);
    auto offer = std::get<FileMessage>(p.tx.send({source}).back());
    auto &entry = *offer.mutable_offer()->mutable_entries(0);
    entry.set_path("../escape");
    auto rejected = p.rx.receive(offer.SerializeAsString());
    require(std::get<FileMessage>(rejected.front()).refuse().reason() == FILE_REFUSAL_BAD_PATH,
            "path traversal");
    entry.set_path("data");
    offer.mutable_offer()->set_total_size(0);
    require(std::get<FileMessage>(p.rx.receive(offer.SerializeAsString()).front()).has_refuse(),
            "forged size");
    fs::create_directory(tmp.root / "outside");
    link_directory(tmp.root / "outside", folder / "data");
    Pair collision(folder);
    collision.submit(true, collision.tx.send({source}));
    collision.flush();
    require(fs::equivalent(folder / "data", tmp.root / "outside") &&
                read(folder / "data (2)") == read(source),
            "link collision");
}
void unicode() {
    Temp tmp;
    auto folder = tmp.root / "in";
    auto name = fs::path(u8"café-撮影-📷.bin");
    std::ofstream(tmp.root / name, std::ios::binary) << "content";
    Pair p(folder);
    p.submit(true, p.tx.send({tmp.root / name}));
    p.flush();
    require(p.count<Finished>() == 2 && read(folder / name) == "content", "Unicode transfer");
    auto difference = fs::last_write_time(tmp.root / name) - fs::last_write_time(folder / name);
    require(std::chrono::abs(difference) < std::chrono::milliseconds(1), "modification time");
    for (auto &event : p.log)
        if (auto info = std::get_if<Started>(&event))
            require(info->names == Names{"café-撮影-📷.bin"}, "Unicode event");
}
void publication() {
    Temp tmp;
    auto folder = tmp.root / "in";
    auto source = tmp.root / "data";
    std::ofstream(source) << "incoming";
    Pair p(folder);
    p.submit(true, p.tx.send({source}));
    p.step();
    p.step();
    p.step();
    std::ofstream(folder / "data") << "local";
    p.flush();
    require(p.count<Failed>() >= 1 && read(folder / "data") == "local" &&
                std::ranges::distance(fs::directory_iterator(folder)) == 1,
            "late collision must preserve the existing file and remove the partial");
}
void replacement() {
    Temp tmp;
    auto source = tmp.root / "data";
    auto folder = tmp.root / "in";
    std::ofstream(source) << "first";
    Pair p(folder);
    p.submit(true, p.tx.send({source}));
    fs::rename(source, tmp.root / "old");
    std::ofstream(source) << "other";
    p.flush();
    require(p.count<Failed>() >= 1 && fs::is_empty(folder), "source replaced with same size");
}
void directories() {
    Temp tmp;
    auto album = tmp.root / "Album", folder = tmp.root / "in", outside = tmp.root / "outside";
    fs::create_directory(album);
    fs::create_directory(outside);
    std::ofstream(album / "file") << "sent";
    for (bool redirect : {false, true}) {
        Pair p(folder);
        p.submit(true, p.tx.send({album}));
        p.step();
        auto target = folder / "Album";
        fs::rename(target, tmp.root / (redirect ? "old-2" : "old-1"));
        if (redirect) {
            link_directory(outside, target);
            p.flush();
            require(p.count<Failed>() >= 1 && fs::is_empty(outside), "directory redirected after acceptance");
        } else {
            fs::create_directory(target);
            p.submit(false, p.rx.cancel({1, true}));
            p.flush();
            require(fs::is_directory(target) && fs::is_empty(target), "cleanup removed a replacement");
        }
        fs::remove(target);
    }

    // Exercise multiple batches of directory records, including a non-ASCII child.
    for (unsigned i = 0; i < 300; ++i)
        std::ofstream(album / std::to_string(i)) << i;
    std::ofstream(album / fs::path(u8"目録")) << "index";
    Transfers tx;
    auto shared = tx.share({album});
    require(shared.list.entries_size() == 303 && shared.list.entries(302).path() == "Album/目録",
            "directory enumeration");
}
void selections() {
    Temp tmp;
    auto folder = tmp.root / "cache", album = tmp.root / "Album";
    fs::create_directory(album);
    std::ofstream(album / "a") << "first";
    std::ofstream(album / "b") << "second";
    Pair p(folder);
    p.rx.policy({});
    auto shared = p.tx.share({album});
    require(shared.list.entries_size() == 3 && shared.list.entries(1).path() == "Album/a", "list");
    require(clipboard_roots(shared.list) == Names{"Album"}, "clipboard roots");
    for (unsigned kind = 0; kind < 4; kind++) {
        auto wrong = shared.list;
        switch (kind) {
        case 0:
            wrong.set_list(0);
            break;
        case 1:
            wrong.set_total_size(0);
            break;
        case 2:
            wrong.mutable_entries(1)->set_path("../a");
            break;
        case 3:
            wrong.mutable_entries(2)->set_path("Album/a");
            break;
        }
        try {
            clipboard_roots(wrong);
            require(false, "invalid clipboard list accepted");
        } catch (const std::invalid_argument &) {
        }
    }
    for (auto id : {2u, 1u}) {
        p.submit(false, p.rx.request(id, shared.list, std::array{id}, folder));
        p.flush();
    }
    require(p.count<Finished>() == 4 && read(folder / "Album/a") == "first" &&
                read(folder / "Album/b") == "second",
            "requested merge");
    p.tx.share({album / "a"});
    p.submit(false, p.rx.request(3, shared.list, std::array{1u}, folder));
    p.flush();
    require(p.count<Unavailable>() == 1, "list replaced");
    shared = p.tx.share({album});
    p.submit(false, p.rx.request(4, shared.list, std::array{1u}, folder));
    p.step();
    p.wire.front().second.mutable_offer()->mutable_entries(0)->set_path("other");
    p.flush();
    require(!fs::exists(folder / "other") && p.count<Unavailable>() == 2, "unsolicited substitution");
    auto second = tmp.root / "cache2";
    fs::create_directory(second);
    fs::create_directory(tmp.root / "outside");
    link_directory(tmp.root / "outside", second / "Album");
    p.submit(false, p.rx.request(5, shared.list, std::array{1u}, second));
    p.flush();
    require(fs::is_empty(tmp.root / "outside") && p.count<Unavailable>() == 3, "parent link");
}
} // namespace
int main() try {
    paths();
    transfer();
    unicode();
    failures();
    publication();
    replacement();
    directories();
    selections();
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
