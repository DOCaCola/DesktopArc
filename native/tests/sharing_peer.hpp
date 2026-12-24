// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clipboard.hpp"
#include "files.hpp"
#include "temp.hpp"
#include <rtc/rtc.hpp>
namespace arc::test {
inline void sharing_peer(rtc::DataChannel &clip, rtc::DataChannel &file, auto &tick) {
    auto require = [](bool ok) {
        if (!ok)
            throw std::runtime_error("sharing peer assertion");
    };
    auto packet = [&](rtc::DataChannel &channel) {
        std::optional<rtc::message_variant> message;
        while (!(message = channel.receive()))
            tick();
        auto &data = std::get<rtc::binary>(*message);
        return std::string(reinterpret_cast<const char *>(data.data()), data.size());
    };
    auto read_clip = [&] {
        clipboard::Message message;
        require(message.ParseFromString(packet(clip)));
        return message;
    };
    auto first = read_clip();
    require(first.has_offer() && first.offer().on_demand() && first.offer().formats_size() == 2);
    clipboard::Message request;
    auto *ask = request.mutable_request();
    ask->set_sequence(first.offer().sequence());
    ask->add_mimes(clipboard::files);
    ask->add_mimes(clipboard::text);
    clip.sendBuffer(request.SerializeAsString());
    files::FileList list;
    for (auto mime : {clipboard::files, clipboard::text}) {
        auto part = read_clip();
        auto &data = part.chunk();
        require(data.last() && data.sequence() == ask->sequence() && data.mime() == mime);
        if (mime == clipboard::files)
            require(list.ParseFromString(data.data()) && list.entries_size() == 2);
        else
            require(data.data() == "Mac\nclipboard\n");
    }
    Temp temp;
    files::Transfers transfers;
    auto exchange = [&](files::Events events) {
        bool done = false;
        for (auto &event : events) {
            if (auto *message = std::get_if<files::FileMessage>(&event))
                file.sendBuffer(message->SerializeAsString());
            else if (std::holds_alternative<files::Finished>(event))
                done = true;
            else
                require(std::holds_alternative<files::Started>(event) ||
                        std::holds_alternative<files::Progress>(event));
        }
        return done;
    };
    uint32_t all[] = {0, 1};
    auto received = temp.root / "in";
    exchange(transfers.request(11, list, all, received));
    while (!exchange(transfers.receive(packet(file)))) {
    }
    auto local = received / "Folder" / "sample.bin";
    require(read(local) == std::string(135000, 'a'));

    // Advertise the received folder in the opposite direction. Include
    // binary data spanning several chunks alongside text and markup.
    auto shared = transfers.share({received / "Folder"});
    auto binary = std::string(145000, '\0');
    binary.back() = 'z';
    clipboard::Sync source({true, true});
    auto offered = source.changed({{{clipboard::files, shared.list.SerializeAsString()},
                                    {clipboard::png, binary},
                                    {clipboard::html, "<p>host</p>"},
                                    {clipboard::rtf, "{\\rtf1 host}"},
                                    {clipboard::text, "host\n"}}});
    clip.sendBuffer(std::get<clipboard::Message>(offered.at(0)).SerializeAsString());
    auto wanted = read_clip();
    require(wanted.has_request() && wanted.request().mimes_size() == 5 && source.receive(wanted).empty());
    while (auto chunk = source.produce())
        clip.sendBuffer(chunk->SerializeAsString());
    exchange(transfers.receive(packet(file)));
    exchange(transfers.receive(packet(file)));
    for (;;) {
        auto batch = transfers.produce();
        if (batch.empty())
            break;
        exchange(std::move(batch));
    }
    while (!exchange(transfers.receive(packet(file)))) {
    }

    // Leave a normal incoming file incomplete. Releasing control must
    // remove it even if no more traffic arrives on the files channel.
    auto partial = temp.root / "pending.bin";
    std::ofstream(partial, std::ios::binary) << std::string(files::ack_interval + 1, 'b');
    exchange(transfers.send({partial}));
    exchange(transfers.receive(packet(file)));
    for (size_t offset = 0; offset < files::ack_interval; offset += files::chunk_size)
        exchange(transfers.produce());
    auto ack = transfers.receive(packet(file));
    require(std::get<files::Progress>(ack.at(0)).bytes == files::ack_interval);
}
} // namespace arc::test
