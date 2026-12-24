// SPDX-License-Identifier: MPL-2.0
#include "clipboard.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using namespace arc::clipboard;
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
template <typename T> T value(const Actions &actions, size_t index = 0) {
    return std::get<T>(actions.at(index));
}
Actions deliver(Sync &peer, const Actions &actions) {
    Actions out;
    for (auto &action : actions)
        if (auto sent = std::get_if<Message>(&action)) {
            Message message;
            check(message.ParseFromString(sent->SerializeAsString()), "clipboard wire format");
            for (auto &r : peer.receive(message))
                out.push_back(std::move(r));
        }
    while (auto chunk = peer.produce())
        out.emplace_back(std::move(*chunk));
    return out;
}
Content plain(std::string data) {
    return {{{text, std::move(data)}}, false};
}
void transfers() {
    Sync a({true, true}), b({true, true});
    std::string bytes(chunk_size * 2 + 3, 'a');
    bytes[chunk_size] = '\0';
    auto request = deliver(b, a.changed(plain(bytes)));
    check(value<PlaceDelayed>(request).sequence == 1, "place");
    auto packets = deliver(a, request);
    check(packets.size() == 3 && value<Message>(packets, 2).chunk().offset() == 2 * chunk_size,
          "chunk count");
    auto done = deliver(b, packets);
    check(value<Receiving>(done, 1).bytes == 2 * chunk_size &&
              value<Receiving>(done, 1).total == bytes.size(),
          "progress");
    check(value<FormatReady>(done, 3).data == bytes && value<TransferFinished>(done, 4).sequence == 1,
          "payload");
    check(a.changed(plain(bytes)).empty() && b.changed(plain(bytes)).empty(), "clipboard loop");
    deliver(a, b.changed(plain("other")));
    check(!a.changed(plain(bytes)).empty(), "new content");
    auto empty = deliver(b, deliver(a, deliver(b, a.changed(plain("")))));
    check(value<FormatReady>(empty, 1).data.empty(), "empty content");
    auto draft = deliver(b, a.changed(plain("abc")));
    auto parts = deliver(a, draft);
    auto invalid = value<Message>(parts);
    invalid.mutable_chunk()->set_offset(1);
    auto cancel = b.receive(invalid);
    check(value<Message>(cancel).has_cancel() && value<TransferCancelled>(cancel, 1).sequence == 4,
          "bad offset");
    check(deliver(b, parts).empty(), "stale data");
    auto next = deliver(b, a.changed(plain("new")));
    auto short_chunk = value<Message>(deliver(a, next));
    short_chunk.mutable_chunk()->set_data("xy");
    check(value<Message>(b.receive(short_chunk)).has_cancel(), "short last chunk");
    check(value<Message>(deliver(a, draft)).has_cancel(), "stale request");
}
void delayed() {
    Sync a({true, true}), b({true, false});
    check(deliver(b, a.changed(plain("first"))).empty(), "direction");
    deliver(b, a.changed(plain("second")));
    auto once = b.accept_held();
    check(value<PlaceDelayed>(once).sequence == 2 && b.accept_held().empty(), "latest only");
    auto result = deliver(b, deliver(a, once));
    check(value<FormatReady>(result, 1).data == "second", "one-shot paste");
    b.configure({true, true});
    auto offered = deliver(b, a.offered({text, html}, false));
    check(offered.size() == 1 && value<PlaceDelayed>(offered).mimes.size() == 2, "on demand");
    auto read = deliver(a, b.needed(3, text));
    check(b.needed(3, text).empty() && value<ReadLocal>(read).mimes == Mimes{text}, "read once");
    auto parts = a.read(3, {{{text, "now"}, {html, "unrequested"}}});
    check(parts.empty(), "eager clipboard chunk");
    while (auto chunk = a.produce())
        parts.emplace_back(std::move(*chunk));
    result = deliver(b, parts);
    check(result.size() == 3 && value<Receiving>(result).total == 0 &&
              value<FormatReady>(result, 1).data == "now",
          "requested only");
    deliver(a, b.needed(3, html));
    check(value<TransferCancelled>(deliver(b, a.read(3, {}))).sequence == 3, "empty read");
    deliver(b, a.offered({text}, false));
    deliver(a, b.needed(4, text));
    auto protected_data = plain("secret");
    protected_data.sensitive = true;
    check(value<TransferCancelled>(deliver(b, a.read(4, protected_data))).sequence == 4,
          "sensitive after offer");
    check(a.send_once(protected_data).empty(), "sensitive snapshot");
    a.configure({false, true, 4});
    check(a.changed(plain("a")).empty() && a.send_once(plain("12345")).empty(), "send restriction");
    auto snapshot = deliver(b, a.send_once(plain("1234")));
    check(!snapshot.empty(), "one-shot copy");
    check(value<TransferCancelled>(b.reset()).sequence == 5, "reset cancels");
    check(deliver(b, deliver(a, snapshot)).empty(), "reset state");
}
void backpressure() {
    Sync a({true, true}), b({true, true});
    auto request = deliver(b, a.changed(plain(std::string(4 * chunk_size, 'a'))));
    auto message = value<Message>(request, 1);
    check(a.receive(message).empty() && a.receive(message).empty(), "read ahead");
    check(a.produce().value().chunk().offset() == 0, "first chunk");
    check(a.receive(message).empty() && a.produce().value().chunk().offset() == chunk_size,
          "duplicate request restarted transmission");
    a.changed(plain("replacement"));
    check(!a.produce(), "superseded content");
    deliver(a, deliver(b, a.changed(plain("another"))));
    a.reset();
    check(!a.produce(), "reset content");
}
void sending() {
    Sync from({true, true}), to({true, true});
    auto messages = deliver(to, from.changed({{{text, std::string(chunk_size + 1, 'a')}, {html, "b"}}}));
    from.receive(value<Message>(messages, 1));
    Sending progress;
    uint64_t count = 0;
    for (unsigned n = 0; n < 3; n++) {
        auto next = from.produce(&progress);
        check(bool(next), "missing clipboard chunk");
        count += next->chunk().data().size();
        check(progress.sequence == 1 && progress.bytes == count && progress.total == chunk_size + 2 &&
                  progress.last == (n == 2),
              "outbound progress");
    }
    check(progress.mimes.size() == 2 && !from.produce(), "outbound formats");
}
void html_text() {
    std::string fragment = "<p>Grüße, 日本語, emoji 🎉</p>";
    auto doc = to_cf_html(fragment);
    check(from_cf_html(doc) == fragment && doc.find("<html>") == 105, "CF_HTML offsets");
    check(!from_cf_html(doc.substr(0, doc.find(fragment) + 1)), "truncation");
    check(from_cf_html("Version:0.9\r\nStartHTML:0000000055\r\nEndHTML:0000000063\r\n<b>a</b>") == "<b>a</b>",
          "HTML range");
    check(to_wire("a\rb\r\nc\n") == "a\nb\nc\n" && to_crlf("a\rb\r\nc\n") == "a\r\nb\r\nc\r\n", "newlines");
}
} // namespace
int main() try {
    transfers();
    delayed();
    backpressure();
    sending();
    html_text();
    std::cout << "Clipboard actions and CF_HTML passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
