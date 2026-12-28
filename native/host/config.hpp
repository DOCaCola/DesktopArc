// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace arc::host {
enum class FileTransfer { Off, ClientToHost, HostToClient, Both };
enum class ConnectionMode { Automatic, DirectOnly, RelayOnly };

struct HostConfig {
    std::string display_name;
    uint16_t signaling_port = 40400, ice_port_first = 40401, ice_port_last = 40499;
    bool advertise = true;
    bool sign_in_host_account = true, sign_in_paired_device = true, attended_approval = true;
    bool session_joining = true;
    bool clipboard_to_client = true, clipboard_from_client = true;
    uint64_t clipboard_max_format_bytes = 32 * 1024 * 1024;
    bool clipboard_sync_sensitive = false;
    bool virtual_displays = true, keep_virtual_displays = true, clients_choose_codec = true;
    std::vector<uint32_t> restore_shortcut{0x11, 0x12, 0x10, 0x7b};
    std::string openh264_path, microphone_endpoint_id;
    uint32_t idle_timeout_minutes = 0, session_time_limit_minutes = 0, local_use_refusal_seconds = 0;
    FileTransfer file_transfer = FileTransfer::Both;
    uint64_t file_transfer_max_bytes = 0;
    std::string broker_url, broker_device_id, broker_account;
    ConnectionMode connection_mode = ConnectionMode::Automatic;
    std::string proxy_url;
    bool presence_names = true, port_mapping = true;

    bool operator==(const HostConfig &) const = default;
    static HostConfig load(const std::filesystem::path &directory);
    static HostConfig update_broker(const std::filesystem::path &directory, std::string url,
                                    std::string device_id, std::string account);
    static HostConfig update_installation(const std::filesystem::path &directory, std::optional<bool> advertise,
                                          std::optional<bool> virtual_displays);
    void save(const std::filesystem::path &directory) const;
    void sign_in_methods(desktoparc::v1::Hello &) const;
    desktoparc::v1::ClipboardSettings clipboard(bool sharing) const;
    bool receives_files() const;
    bool sends_files() const;
};
} // namespace arc::host
