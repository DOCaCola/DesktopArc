// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "protocol.hpp"
#include <sqlite3.h>

namespace arc::broker {
struct Account {
    int64_t id;
    std::string email, name;
    Json public_info() const;
};
struct DeviceRecord {
    std::string id;
    int64_t owner;
    std::string key, role, name, platform;
    std::optional<int64_t> last_seen;
};
class Rejection : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};
// One connection per serialized broker executor. Multi-step writes reserve
// the database before checking or redeeming a single-use token.
class Store {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database{nullptr, sqlite3_close};
    sqlite3 *db() const { return database.get(); }
    Json register_key(int64_t owner, const Json &profile, int64_t now);

  public:
    explicit Store(const std::filesystem::path &);
    std::optional<Account> add_account(View email, View name, View password, int64_t now);
    std::optional<Account> verify(View email, View password) const;
    Account account(int64_t id) const;
    std::vector<Account> accounts() const;
    std::vector<DeviceRecord> devices(int64_t owner) const;
    std::optional<DeviceRecord> device(View id) const;
    std::optional<DeviceRecord> by_key(View key) const;
    void update(View id, View name, View platform);
    void last_seen(View id, int64_t now);
    std::optional<DeviceRecord> remove(View id, bool announce);
    std::vector<DeviceRecord> removals();
    std::string token(int64_t owner, int64_t expires);
    std::string login(int64_t owner, int64_t expires);
    std::optional<int64_t> session(View token, int64_t now) const;
    void logout(View token);
    Json authorize(const Address &, const Json &request, int64_t now);
    std::optional<Json> pending(View code, int64_t now) const;
    bool decide(View code, int64_t owner, bool approve, int64_t now);
    Json poll(const Address &, const Json &request, int64_t now);
    Json enroll(const Address &, const Json &request, int64_t now);
    void purge(int64_t now);
};
} // namespace arc::broker
