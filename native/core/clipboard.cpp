// SPDX-License-Identifier: MPL-2.0
#include "clipboard.hpp"
#include <algorithm>
#include <charconv>
#include <cstdio>

namespace arc::clipboard {
namespace {
std::string normalize(std::string_view s, std::string_view ending) {
    std::string result;
    result.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\r' || s[i] == '\n') {
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n')
                ++i;
            result += ending;
        } else
            result += s[i];
    }
    return result;
}
Message cancel_message(uint64_t sequence) {
    Message m;
    m.mutable_cancel()->set_sequence(sequence);
    return m;
}
Message request_message(uint64_t sequence, const Mimes &names) {
    Message m;
    auto *req = m.mutable_request();
    req->set_sequence(sequence);
    for (auto &mime : names)
        req->add_mimes(mime);
    return m;
}
} // namespace
std::string to_wire(std::string_view input) {
    return normalize(input, "\n");
}
std::string to_crlf(std::string_view input) {
    return normalize(input, "\r\n");
}

std::string to_cf_html(std::string_view input) {
    constexpr std::string_view prefix = "<html><body>\r\n<!--StartFragment-->";
    constexpr std::string_view suffix = "<!--EndFragment-->\r\n</body></html>";
    std::string header = "Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\nStartFragment:"
                         "0000000000\r\nEndFragment:0000000000\r\n";
    auto start = header.size() + prefix.size(), end = start + input.size();
    size_t pos = 0;
    for (size_t offset : {header.size(), end + suffix.size(), start, end}) {
        pos = header.find("0000000000", pos);
        auto digits = std::to_string(offset);
        if (digits.size() > 10)
            throw std::length_error("CF_HTML offset");
        pos += 10;
        header.replace(pos - digits.size(), digits.size(), digits);
    }
    return header.append(prefix).append(input).append(suffix);
}
std::optional<std::string> from_cf_html(std::string_view document) {
    auto header = document.substr(0, document.find('<'));
    auto offset = [&](std::string_view label) -> std::optional<size_t> {
        auto pos = header.find(label);
        if (pos == header.npos || (pos && header[pos - 1] != '\n'))
            return {};
        auto value = header.substr(pos + label.size());
        auto start = value.find_first_not_of(" \t");
        if (start == value.npos)
            return {};
        value.remove_prefix(start);
        value = value.substr(0, value.find_first_of("\r\n"));
        value = value.substr(0, value.find_last_not_of(" \t") + 1);
        size_t n;
        auto result = std::from_chars(value.data(), value.data() + value.size(), n);
        if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
            return {};
        return n;
    };
    auto start = offset("StartFragment:"), end = offset("EndFragment:");
    if (!start || !end) {
        start = offset("StartHTML:");
        end = offset("EndHTML:");
    }
    if (!start || !end || *start > *end || *end > document.size())
        return {};
    return std::string(document.substr(*start, *end - *start));
}
Actions Sync::configure(Settings updated) {
    auto cancel_transfers = updated.restricts(settings);
    settings = updated;
    return cancel_transfers ? reset() : Actions{};
}
Actions Sync::reset() {
    outgoing.reset();
    held.reset();
    remote_holds.clear();
    Actions out;
    cancel(out, false);
    return out;
}
Actions Sync::changed(Content content) {
    if (!settings.send) {
        outgoing.reset();
        return {};
    }
    if (!content.formats.empty() && std::ranges::all_of(content.formats, [&](auto &item) {
            auto it = remote_holds.find(item.first);
            return it != remote_holds.end() && it->second == item.second;
        }))
        return {};
    return send_once(std::move(content));
}
Actions Sync::send_once(Content content) {
    return offer(std::move(content), false);
}
Actions Sync::offered(Mimes names, bool sensitive) {
    Content content{{}, sensitive};
    if (settings.send)
        for (auto &name : names)
            content.formats.try_emplace(std::move(name));
    return offer(std::move(content), true);
}
Actions Sync::offer(Content content, bool on_demand) {
    outgoing.reset();
    std::erase_if(content.formats, [&](auto &f) { return f.second.size() > settings.max_bytes; });
    if (content.formats.empty() || (content.sensitive && !settings.sensitive))
        return {};
    Message m;
    auto *offer = m.mutable_offer();
    offer->set_sequence(next++);
    offer->set_sensitive(content.sensitive);
    offer->set_on_demand(on_demand);
    for (auto &[mime, data] : content.formats) {
        auto *f = offer->add_formats();
        f->set_mime(mime);
        f->set_size(data.size());
    }
    remote_holds.clear();
    if (!on_demand)
        remote_holds = content.formats;
    outgoing = Outgoing{offer->sequence(), on_demand, std::move(content.formats), {}, {}};
    return {std::move(m)};
}
Actions Sync::read(uint64_t sequence, Content content) {
    if (!outgoing || outgoing->sequence != sequence || !outgoing->on_demand)
        return {};
    bool supplied = false;
    if (settings.sensitive || !content.sensitive) {
        for (auto &[mime, data] : content.formats)
            if (outgoing->pending.erase(mime) && data.size() <= settings.max_bytes) {
                outgoing->data.at(mime) = std::move(data);
                outgoing->ready.push_back(mime);
                supplied = true;
            }
    }
    if (supplied)
        return {};
    outgoing.reset();
    return {cancel_message(sequence)};
}
bool Sync::awaiting(uint64_t sequence, const std::string &mime) const {
    return outgoing && outgoing->sequence == sequence && outgoing->pending.contains(mime);
}
bool Sync::advertises(const std::string &mime) const {
    return outgoing && outgoing->data.contains(mime);
}
std::optional<Message> Sync::produce(Sending *progress) {
    if (!outgoing || outgoing->ready.empty())
        return {};
    auto &tx = *outgoing;
    auto &mime = tx.ready.front();
    auto &data = tx.data.at(mime);
    auto count = std::min(chunk_size, data.size() - tx.offset);
    Message message;
    auto *chunk = message.mutable_chunk();
    chunk->set_sequence(tx.sequence);
    chunk->set_mime(mime);
    chunk->set_offset(tx.offset);
    chunk->set_data(data.data() + tx.offset, count);
    if (progress) {
        if (!tx.offset)
            tx.sent.push_back(mime);
        tx.bytes += count;
        uint64_t remaining = 0;
        for (auto &name : tx.ready)
            remaining += tx.data.at(name).size();
        remaining -= tx.offset + count;
        *progress = {tx.sequence, tx.sent, tx.bytes, tx.bytes + remaining,
                     tx.ready.size() == 1 && tx.offset + count == data.size() && tx.pending.empty()};
        if (progress->last) {
            tx.sent.clear();
            tx.bytes = 0;
        }
    }
    tx.offset += count;
    if (tx.offset == data.size()) {
        chunk->set_last(true);
        if (tx.on_demand)
            data = {};
        tx.ready.pop_front();
        tx.offset = 0;
    }
    return message;
}
Actions Sync::needed(uint64_t sequence, const std::string &mime) {
    if (!incoming || incoming->sequence != sequence)
        return {};
    auto it = incoming->formats.find(mime);
    if (it == incoming->formats.end() || it->second.requested)
        return {};
    it->second.requested = true;
    return {request_message(sequence, {mime})};
}
Actions Sync::accept_held() {
    if (!held)
        return {};
    Actions out;
    cancel(out, false);
    place(*held, out);
    held.reset();
    return out;
}
void Sync::place(const desktoparc::v1::ClipboardOffer &offer, Actions &out) {
    if (offer.sensitive() && !settings.sensitive)
        return;
    Transfer transfer{offer.sequence(), {}};
    Mimes mimes;
    for (auto &f : offer.formats()) {
        if (!offer.on_demand() && f.size() > settings.max_bytes)
            continue;
        Incoming format;
        if (!offer.on_demand()) {
            format.expected = f.size();
            format.requested = true;
        }
        if (transfer.formats.emplace(f.mime(), std::move(format)).second)
            mimes.push_back(f.mime());
    }
    if (mimes.empty())
        return;
    incoming = std::move(transfer);
    out.emplace_back(PlaceDelayed{offer.sequence(), mimes, offer.sensitive()});
    if (!offer.on_demand())
        out.emplace_back(request_message(offer.sequence(), mimes));
}
Actions Sync::request(const desktoparc::v1::ClipboardRequest &req) {
    if (!outgoing || outgoing->sequence != req.sequence())
        return {cancel_message(req.sequence())};
    Actions out;
    Mimes read;
    std::set<std::string> seen;
    for (auto &mime : req.mimes()) {
        auto it = outgoing->data.find(mime);
        if (it == outgoing->data.end() || !seen.insert(mime).second ||
            std::ranges::find(outgoing->ready, mime) != outgoing->ready.end())
            continue;
        if (outgoing->on_demand) {
            if (outgoing->pending.insert(mime).second)
                read.push_back(mime);
        } else
            outgoing->ready.push_back(mime);
    }
    if (!read.empty())
        out.emplace_back(ReadLocal{req.sequence(), std::move(read)});
    if (out.empty() && outgoing->pending.empty() && outgoing->ready.empty())
        out.emplace_back(cancel_message(req.sequence()));
    return out;
}
void Sync::cancel(Actions &out, bool notify) {
    if (!incoming)
        return;
    bool unfinished =
        std::ranges::any_of(incoming->formats, [](auto &item) { return !item.second.complete; });
    if (notify)
        out.emplace_back(cancel_message(incoming->sequence));
    if (unfinished || notify)
        out.emplace_back(TransferCancelled{incoming->sequence});
    incoming.reset();
}
Actions Sync::chunk(const desktoparc::v1::ClipboardChunk &c) {
    Actions out;
    if (!incoming || incoming->sequence != c.sequence())
        return out;
    auto it = incoming->formats.find(c.mime());
    if (it == incoming->formats.end())
        return out;
    auto &format = it->second;
    auto limit = format.expected.value_or(settings.max_bytes);
    if (!format.requested || format.complete || c.offset() != format.received ||
        c.data().size() > chunk_size || c.data().size() > limit - format.received) {
        cancel(out, true);
        return out;
    }
    format.data += c.data();
    format.received = format.data.size();
    if (c.last()) {
        if (format.expected && format.data.size() != *format.expected) {
            cancel(out, true);
            return out;
        }
        format.complete = true;
        remote_holds[c.mime()] = format.data;
    }
    Receiving progress{c.sequence(), {}, 0, 0};
    bool complete = true, known = true;
    for (auto &[mime, f] : incoming->formats)
        if (f.requested) {
            progress.mimes.push_back(mime);
            progress.bytes += f.received;
            if (f.expected)
                progress.total += *f.expected;
            else
                known = false;
            complete &= f.complete;
        }
    if (!known)
        progress.total = 0;
    out.emplace_back(std::move(progress));
    if (c.last())
        out.emplace_back(FormatReady{c.sequence(), c.mime(), std::move(format.data)});
    if (complete)
        out.emplace_back(TransferFinished{c.sequence()});
    return out;
}
Actions Sync::receive(const Message &m) {
    Actions out;
    switch (m.body_case()) {
    case Message::kOffer:
        cancel(out, false);
        remote_holds.clear();
        held.reset();
        if (settings.receive)
            place(m.offer(), out);
        else
            held = m.offer();
        break;
    case Message::kRequest:
        return request(m.request());
    case Message::kChunk:
        return chunk(m.chunk());
    case Message::kCancel:
        if (incoming && incoming->sequence == m.cancel().sequence()) {
            incoming.reset();
            out.emplace_back(TransferCancelled{m.cancel().sequence()});
        }
        break;
    case Message::BODY_NOT_SET:
        break;
    }
    return out;
}
} // namespace arc::clipboard
