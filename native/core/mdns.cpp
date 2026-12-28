// SPDX-License-Identifier: MPL-2.0
#include "mdns.hpp"
#include <tuple>

namespace arc::discovery {
namespace {
constexpr unsigned a = 1, ptr = 12, txt = 16, aaaa = 28, srv = 33;
using Labels = std::vector<std::string>;
const Labels service{"_desktoparc", "_tcp", "local"};
constexpr size_t record_limit = 4096; // Per round, including additional records.
struct Invalid {};

std::string fold(std::string text) {
    for (auto &ch : text)
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    return text;
}

bool instance_name(const Labels &name) {
    return name.size() == 4 && std::equal(service.begin(), service.end(), name.begin() + 1);
}

std::string hostname(const Labels &name) {
    if (name.size() < 2 || fold(name.back()) != "local")
        return {};
    std::string result;
    for (auto &label : name) {
        if (label.find_first_of("./\\:[] \t\r\n") != std::string::npos)
            return {};
        if (!result.empty())
            result += '.';
        result += label;
    }
    return result;
}

class Reader {
    std::span<const uint8_t> data;
    size_t pos, limit;

  public:
    Reader(std::span<const uint8_t> data, size_t start, size_t end) : data(data), pos(start), limit(end) {}
    bool done() const { return pos == limit; }
    std::span<const uint8_t> take(size_t count) {
        if (count > limit - pos)
            throw Invalid{};
        auto bytes = data.subspan(pos, count);
        pos += count;
        return bytes;
    }
    unsigned word() {
        auto bytes = take(2);
        return (unsigned(bytes[0]) << 8) | bytes[1];
    }
    Reader record() {
        auto size = word();
        take(size);
        return {data, pos - size, pos};
    }
    std::string text(size_t count) {
        auto bytes = take(count);
        if (std::ranges::find(bytes, 0) != bytes.end())
            throw Invalid{};
        return {reinterpret_cast<const char *>(bytes.data()), count};
    }
    Labels name() {
        Labels result;
        Reader cursor = *this;
        bool jumped = false;
        size_t length = 1;
        unsigned pointers = 0;
        for (;;) {
            auto before = cursor.pos;
            unsigned n = cursor.take(1).front();
            if ((n & 192) == 192) {
                unsigned offset = ((n & 63) << 8) | cursor.take(1).front();
                // Each pointer must reference an earlier, complete suffix.
                if (offset < 12 || offset >= before || ++pointers > 128)
                    throw Invalid{};
                if (!jumped)
                    pos = cursor.pos;
                jumped = true;
                cursor = Reader(data, offset, before);
            } else if (n == 0) {
                if (!jumped)
                    pos = cursor.pos;
                return result;
            } else {
                length += n + 1;
                if (n > 63 || length > 255)
                    throw Invalid{};
                result.push_back(cursor.text(n));
            }
        }
    }
    Text attributes() {
        Text values;
        while (!done()) {
            auto size = take(1).front();
            auto field = text(size);
            auto split = field.find('=');
            if (split != field.npos)
                values.try_emplace(fold(field.substr(0, split)), field.substr(split + 1));
        }
        return values;
    }
    template <class Address> Address address() {
        typename Address::bytes_type bytes;
        std::ranges::copy(take(bytes.size()), bytes.begin());
        return Address(bytes);
    }
};

// Bound follow-up datagrams to fit a single ordinary link packet.
class Questions {
    std::vector<Datagram> packets;
    unsigned count = 0;

  public:
    void ask(const Labels &name, unsigned type) {
        Datagram question;
        for (auto &label : name) {
            question.push_back(uint8_t(label.size()));
            question.insert(question.end(), label.begin(), label.end());
        }
        // Windows DNS-SD needs explicit QU even from an ephemeral source port.
        question.insert(question.end(), {0, 0, uint8_t(type), 0x80, 1});
        if (packets.empty() || packets.back().size() + question.size() > 1400) {
            packets.emplace_back(12, 0);
            count = 0;
        }
        auto &packet = packets.back();
        packet.insert(packet.end(), question.begin(), question.end());
        ++count;
        packet[4] = uint8_t(count >> 8);
        packet[5] = uint8_t(count);
    }
    std::vector<Datagram> finish() { return std::move(packets); }
};
} // namespace

Datagram Answers::question() {
    Questions packet;
    packet.ask(service, ptr);
    auto result = packet.finish();
    return std::move(result.front());
}

bool Answers::decode(std::span<const uint8_t> packet) {
    Reader reader(packet, 0, packet.size());
    reader.word();
    if ((reader.word() & 0xfa0f) != 0x8000)
        return false;
    auto questions = reader.word();
    auto answers = reader.word();
    auto authority = reader.word();
    auto additional = reader.word();
    records = answers + authority + additional;
    if (records > packet.size() / 11)
        return false;
    for (unsigned i = 0; i < questions; ++i) {
        reader.name();
        reader.take(4);
    }
    for (size_t i = 0; i < records; ++i) {
        auto owner = reader.name();
        auto type = reader.word();
        auto klass = reader.word() & 0x7fff;
        auto ttl = reader.take(4);
        auto body = reader.record();
        if ((i >= answers && i < answers + authority) || klass != 1 ||
            std::ranges::all_of(ttl, [](auto b) { return b == 0; }))
            continue;
        for (auto &label : owner)
            label = fold(std::move(label));
        if (type == ptr && owner == service) {
            auto name = body.name();
            if (name.empty())
                continue;
            auto instance = name.front();
            for (auto &label : name)
                label = fold(std::move(label));
            if (instance_name(name))
                instances[name.front()] = std::move(instance);
        } else if (type == srv && instance_name(owner)) {
            body.take(4); // priority and weight
            auto port = body.word();
            auto target = fold(hostname(body.name()));
            if (!target.empty() && port)
                services[owner.front()] = {target, uint16_t(port)};
        } else if (type == txt && instance_name(owner)) {
            texts[owner.front()] = body.attributes();
        } else if (type == a || type == aaaa) {
            auto target = hostname(owner);
            if (target.empty())
                continue;
            if (type == a) {
                addresses[target].insert(body.address<ip::address_v4>());
            } else {
                auto value = body.address<ip::address_v6>();
                if (!value.is_link_local())
                    addresses[target].insert(value);
            }
        } else {
            continue;
        }
        if (!body.done())
            return false;
    }
    return reader.done();
}

bool Answers::add(std::span<const uint8_t> packet) try {
    // Commit only after every section parses, including the final record.
    Answers incoming;
    if (packet.size() > packet_limit || !incoming.decode(packet) || records + incoming.records > record_limit)
        return false;
    records += incoming.records;
    auto merge = [](auto &into, auto &from) {
        for (auto &[key, value] : from)
            into.insert_or_assign(key, std::move(value));
    };
    merge(instances, incoming.instances);
    merge(services, incoming.services);
    merge(texts, incoming.texts);
    for (auto &[name, ips] : incoming.addresses)
        addresses[name].merge(ips);
    return true;
} catch (Invalid) {
    return false;
}

std::vector<Datagram> Answers::missing() const {
    Questions packets;
    std::set<std::string> requested;
    for (auto &[key, instance] : instances) {
        auto name = service;
        name.insert(name.begin(), instance);
        auto it = services.find(key);
        if (it == services.end()) {
            packets.ask(name, srv);
        } else {
            auto &target = it->second.first;
            if (!addresses.contains(target) && requested.insert(target).second) {
                Labels labels;
                for (size_t start = 0; start < target.size();) {
                    auto end = target.find('.', start);
                    labels.push_back(target.substr(start, end - start));
                    if (end == target.npos)
                        break;
                    start = end + 1;
                }
                packets.ask(labels, a);
                packets.ask(labels, aaaa);
            }
        }
        if (!texts.contains(key))
            packets.ask(name, txt);
    }
    return packets.finish();
}

bool Subnet::contains(ip::address other) const {
    if (other.is_v4() != address.is_v4())
        return false;
    auto same = [](auto own, auto remote, auto mask) {
        for (size_t i = 0; i < own.size(); ++i)
            if ((own[i] ^ remote[i]) & mask[i])
                return false;
        return true;
    };
    if (address.is_v4())
        return same(address.to_v4().to_bytes(), other.to_v4().to_bytes(), mask.to_v4().to_bytes());
    return same(address.to_v6().to_bytes(), other.to_v6().to_bytes(), mask.to_v6().to_bytes());
}

std::vector<Host> Answers::hosts(std::span<const Subnet> networks) const {
    std::vector<Host> result;
    auto order = [&](ip::address value) {
        bool local = std::ranges::any_of(networks, [&](auto &network) { return network.contains(value); });
        return std::tuple(!local, value.is_v6(), value);
    };
    for (auto &[key, instance] : instances) {
        auto it = services.find(key);
        if (it == services.end())
            continue;
        auto &[target, port] = it->second;
        Host host{instance, target, port, {}, {}, {}, {}, {}};
        if (auto fields = texts.find(key); fields != texts.end())
            host.read(fields->second);
        if (auto found = addresses.find(target); found != addresses.end()) {
            std::vector<ip::address> sorted(found->second.begin(), found->second.end());
            std::ranges::sort(sorted, {}, order);
            for (auto &value : sorted)
                host.addresses.push_back(value.to_string());
        }
        result.push_back(std::move(host));
    }
    return result;
}
} // namespace arc::discovery
