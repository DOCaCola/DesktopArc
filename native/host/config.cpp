// SPDX-License-Identifier: MPL-2.0
#include "config.hpp"
#include "state_file.hpp"
#include <toml++/toml.hpp>
#include <array>
#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

namespace arc::host {
namespace {
constexpr std::array files{"off", "client_to_host", "host_to_client", "both"};
constexpr std::array modes{"automatic", "direct_only", "relay_only"};

// Keep one list of on-disk keys for both directions.
template <class Config, class Visit> void fields(Config &c, Visit visit) {
    visit("display_name", c.display_name);
    visit("signaling_port", c.signaling_port);
    visit("ice_port_first", c.ice_port_first);
    visit("ice_port_last", c.ice_port_last);
    visit("advertise", c.advertise);
    visit("sign_in_host_account", c.sign_in_host_account);
    visit("sign_in_paired_device", c.sign_in_paired_device);
    visit("attended_approval", c.attended_approval);
    visit("session_joining", c.session_joining);
    visit("clipboard_to_client", c.clipboard_to_client);
    visit("clipboard_from_client", c.clipboard_from_client);
    visit("clipboard_max_format_bytes", c.clipboard_max_format_bytes);
    visit("clipboard_sync_sensitive", c.clipboard_sync_sensitive);
    visit("virtual_displays", c.virtual_displays);
    visit("keep_virtual_displays", c.keep_virtual_displays);
    visit("clients_choose_codec", c.clients_choose_codec);
    visit("restore_shortcut", c.restore_shortcut);
    visit("openh264_path", c.openh264_path);
    visit("microphone_endpoint_id", c.microphone_endpoint_id);
    visit("idle_timeout_minutes", c.idle_timeout_minutes);
    visit("session_time_limit_minutes", c.session_time_limit_minutes);
    visit("local_use_refusal_seconds", c.local_use_refusal_seconds);
    visit("file_transfer", c.file_transfer, files);
    visit("file_transfer_max_bytes", c.file_transfer_max_bytes);
    visit("broker_url", c.broker_url);
    visit("broker_device_id", c.broker_device_id);
    visit("broker_account", c.broker_account);
    visit("connection_mode", c.connection_mode, modes);
    visit("proxy_url", c.proxy_url);
    visit("presence_names", c.presence_names);
    visit("port_mapping", c.port_mapping);
}
[[noreturn]] void invalid(std::string_view key) {
    throw std::invalid_argument("invalid host setting " + std::string(key));
}
template <class T> T scalar(const toml::node &node, std::string_view key) {
    if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, std::string>) {
        if (auto value = node.value_exact<T>())
            return *value;
    } else {
        if (auto value = node.value_exact<int64_t>(); value && std::in_range<T>(*value))
            return T(*value);
    }
    invalid(key);
}
template <class T> void decode(const toml::node &node, std::string_view key, T &out) {
    out = scalar<T>(node, key);
}
void decode(const toml::node &node, std::string_view key, std::vector<uint32_t> &out) {
    auto keys = node.as_array();
    if (!keys)
        invalid(key);
    out.clear();
    for (auto &item : *keys)
        out.push_back(scalar<uint32_t>(item, key));
}
template <class T, class Names>
void decode(const toml::node &node, std::string_view key, T &out, const Names &names) {
    auto name = scalar<std::string>(node, key);
    for (size_t i = 0; i < names.size(); ++i)
        if (name == names[i]) {
            out = T(i);
            return;
        }
    invalid(key);
}
template <class T> auto encode(const T &value) {
    if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, std::string>)
        return value;
    else {
        if (!std::in_range<int64_t>(value))
            throw std::out_of_range("host setting exceeds TOML integer range");
        return int64_t(value);
    }
}
toml::array encode(const std::vector<uint32_t> &keys) {
    toml::array result;
    for (auto key : keys)
        result.push_back(int64_t(key));
    return result;
}
template <class T, class Names> auto encode(T value, const Names &names) {
    return std::string(names.at(size_t(value)));
}
HostConfig parse_config(const toml::table &table) {
    HostConfig config;
    fields(config, [&](std::string_view key, auto &value, const auto &...names) {
        if (auto node = table.get(key))
            decode(*node, key, value, names...);
    });
    if (config.ice_port_first > config.ice_port_last)
        invalid("ice_port_last (below ice_port_first)");
    if (config.ice_port_first == 0 && config.ice_port_last != 0)
        invalid("ice_port_first (zero requires ice_port_last = 0)");
    return config;
}
// toml++ source columns count UTF-8 code points. Preserve comments, unknown
// fields and the original spelling of every unrelated setting.
size_t offset(const std::string &text, toml::source_position position) {
    size_t i = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    for (unsigned line = 1; line < position.line; ++line)
        i = text.find('\n', i) + 1;
    for (unsigned column = 1; column < position.column; ++column) {
        do {
            ++i;
        } while (i < text.size() && (text[i] & 0xc0) == 0x80);
    }
    return i;
}
} // namespace

HostConfig HostConfig::load(const std::filesystem::path &directory) {
    return parse_config(toml::parse(state::read(directory / L"host.toml").value_or("")));
}

static HostConfig edit_settings(const std::filesystem::path &directory, auto edit_fields) {
    auto path = directory / L"host.toml";
    auto text = state::read(path).value_or("");
    auto table = toml::parse(text);
    auto config = parse_config(table);
    struct Edit {
        size_t begin, end;
        std::string value;
    };
    std::vector<Edit> edits;
    std::string insert;
    auto change = [&](const char *key, auto &field, auto value) {
        field = std::move(value);
        std::ostringstream encoded;
        encoded << toml::value(field);
        if (auto node = table.get(key)) {
            auto source = node->source();
            edits.push_back({offset(text, source.begin), offset(text, source.end), encoded.str()});
        } else {
            insert += std::string(key) + " = " + encoded.str() + (text.find("\r\n") != text.npos ? "\r\n" : "\n");
        }
    };
    edit_fields(config, change);
    std::ranges::sort(edits, std::greater{}, &Edit::begin);
    for (const auto &edit : edits)
        text.replace(edit.begin, edit.end - edit.begin, edit.value);
    text.insert(text.starts_with("\xef\xbb\xbf") ? 3 : 0, insert);
    if (parse_config(toml::parse(text)) != config)
        throw std::runtime_error("cannot preserve host settings");
    state::publish(path, text);
    return config;
}

HostConfig HostConfig::update_broker(const std::filesystem::path &directory, std::string url,
                                     std::string device_id, std::string account) {
    return edit_settings(directory, [&](auto &config, auto change) {
        change("broker_url", config.broker_url, std::move(url));
        change("broker_device_id", config.broker_device_id, std::move(device_id));
        change("broker_account", config.broker_account, std::move(account));
    });
}
HostConfig HostConfig::update_installation(const std::filesystem::path &directory, std::optional<bool> advertise,
                                            std::optional<bool> virtual_displays) {
    return edit_settings(directory, [&](auto &config, auto change) {
        if (advertise)
            change("advertise", config.advertise, *advertise);
        if (virtual_displays)
            change("virtual_displays", config.virtual_displays, *virtual_displays);
    });
}
void HostConfig::save(const std::filesystem::path &directory) const {
    toml::table table;
    fields(*this, [&](std::string_view key, const auto &value, const auto &...names) {
        table.insert(key, encode(value, names...));
    });
    std::ostringstream text;
    text.exceptions(std::ios::badbit | std::ios::failbit);
    text << table << std::endl;
    state::publish(directory / L"host.toml", text.str());
}
void HostConfig::sign_in_methods(desktoparc::v1::Hello &hello) const {
    using namespace desktoparc::v1;
    hello.clear_sign_in_methods();
    if (sign_in_host_account)
        hello.add_sign_in_methods(SIGN_IN_METHOD_HOST_ACCOUNT);
    if (sign_in_paired_device)
        hello.add_sign_in_methods(SIGN_IN_METHOD_PAIRED_DEVICE);
    if (attended_approval)
        hello.add_sign_in_methods(SIGN_IN_METHOD_ATTENDED_APPROVAL);
}
desktoparc::v1::ClipboardSettings HostConfig::clipboard(bool sharing) const {
    desktoparc::v1::ClipboardSettings settings;
    settings.set_to_client(sharing && clipboard_to_client);
    settings.set_from_client(sharing && clipboard_from_client);
    settings.set_max_format_bytes(clipboard_max_format_bytes);
    settings.set_sync_sensitive(clipboard_sync_sensitive);
    return settings;
}
bool HostConfig::receives_files() const {
    return file_transfer == FileTransfer::Both || file_transfer == FileTransfer::ClientToHost;
}
bool HostConfig::sends_files() const {
    return file_transfer == FileTransfer::Both || file_transfer == FileTransfer::HostToClient;
}
} // namespace arc::host
