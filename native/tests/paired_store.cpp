// SPDX-License-Identifier: MPL-2.0
#include "paired.hpp"
#include "temp.hpp"
#include <iostream>
#include <windows.h>

using namespace arc::host;
namespace fs = std::filesystem;
static void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
int main() try {
    arc::test::Temp temp;
    const auto path = temp.root / "paired-devices.json";
    const auto key = arc::identity::Device::generate().public_key().fingerprint();
    auto access = load_pairings(temp.root, {});
    check(!access.paired(key) && !fs::exists(path), "empty startup");
    const auto original = R"({"devices":[{"fingerprint":")" + key.hex() +
        R"(","device_name":"Laptop","account":"demo","role":1,"paired_at":123}]})";
    std::ofstream(path, std::ios::binary) << original;
    access = load_pairings(temp.root, {});
    const auto pairing = access.paired(key);
    check(pairing && pairing->account.role == pb::ROLE_OWNER && pairing->paired_at == 123 &&
              pairing->name == "Laptop", "read installed format");
    auto lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(lock != INVALID_HANDLE_VALUE, "lock old file");
    bool blocked = false;
    try {
        access.revoke(key);
    } catch (const std::system_error &error) {
        // Replacing a destination held without FILE_SHARE_DELETE can
        // report access denied at the rename or a sharing violation at open.
        blocked = error.code().value() == ERROR_ACCESS_DENIED ||
                  error.code().value() == ERROR_SHARING_VIOLATION;
    }
    CloseHandle(lock);
    check(blocked && access.paired(key) && arc::test::read(path) == original, "failed atomic replacement");
    check(!fs::exists(temp.root / "paired-devices.json.tmp"), "temporary file cleanup");
    access.pair(key, {{"demo", pb::ROLE_VIEWER}, "renamed", 456});
    auto restarted = load_pairings(temp.root, {});
    const auto updated = restarted.paired(key);
    check(updated && updated->account.role == pb::ROLE_VIEWER && updated->name == "renamed" &&
              updated->paired_at == 456, "replacement after restart");
    restarted.revoke(key);
    check(!load_pairings(temp.root, {}).paired(key), "revocation after restart");
    std::ofstream(path, std::ios::binary) << "{";
    try {
        load_pairings(temp.root, {});
    } catch (const std::exception &) {
        check(arc::test::read(path) == "{", "preserve malformed store");
        return 0;
    }
    throw std::runtime_error("accepted a damaged store");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
