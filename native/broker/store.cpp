// SPDX-License-Identifier: MPL-2.0
#include "store.hpp"
#include "schema.hpp"
#include <argon2.h>
#include <openssl/rand.h>

namespace arc::broker {
namespace {
using Hash = std::array<uint8_t, 32>;
Hash digest(View value) {
    Hash hash;
    if (EVP_Digest(value.data(), value.size(), hash.data(), nullptr, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("broker token digest");
    return hash;
}
void check(sqlite3 *db, int result) {
    if (result != SQLITE_OK)
        throw std::runtime_error(sqlite3_errmsg(db));
}
void exec(sqlite3 *db, const char *text) {
    check(db, sqlite3_exec(db, text, nullptr, nullptr, nullptr));
}
struct Transaction {
    sqlite3 *db;
    bool open = true;
    explicit Transaction(sqlite3 *db) : db(db) { exec(db, "BEGIN IMMEDIATE"); }
    ~Transaction() {
        if (open)
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void commit() {
        exec(db, "COMMIT");
        open = false;
    }
};
class Query {
    sqlite3 *db;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt{nullptr, sqlite3_finalize};
    void bind(int i, View value) {
        check(db, sqlite3_bind_text64(stmt.get(), i, value.empty() ? "" : value.data(), value.size(),
                                      SQLITE_TRANSIENT, SQLITE_UTF8));
    }
    void bind(int i, int64_t value) { check(db, sqlite3_bind_int64(stmt.get(), i, value)); }
    void bind(int i, const Hash &value) {
        check(db, sqlite3_bind_blob(stmt.get(), i, value.data(), int(value.size()), SQLITE_TRANSIENT));
    }

  public:
    template <class... Args> Query(sqlite3 *db, const char *sql, const Args &...values) : db(db) {
        sqlite3_stmt *raw = nullptr;
        check(db, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
        stmt.reset(raw);
        int index = 0;
        (bind(++index, values), ...);
    }
    bool row() {
        auto result = sqlite3_step(stmt.get());
        if (result == SQLITE_ROW)
            return true;
        if (result != SQLITE_DONE)
            check(db, result);
        return false;
    }
    bool run() {
        if (row())
            throw std::logic_error("unexpected database row");
        return sqlite3_changes(db) > 0;
    }
    std::string text(int i) const {
        auto value = sqlite3_column_text(stmt.get(), i);
        if (!value)
            throw std::runtime_error("missing database value");
        return {reinterpret_cast<const char *>(value),
                static_cast<size_t>(sqlite3_column_bytes(stmt.get(), i))};
    }
    bool missing(int i) const { return sqlite3_column_type(stmt.get(), i) == SQLITE_NULL; }
    int64_t number(int i) const { return sqlite3_column_int64(stmt.get(), i); }
    Account account() const { return {number(0), text(1), text(2)}; }
    DeviceRecord device() const {
        DeviceRecord entry{text(0), number(1), text(2), text(3), text(4), text(5), {}};
        if (!missing(6))
            entry.last_seen = number(6);
        return entry;
    }
};
struct Description {
    std::string key, role, name, platform;
    explicit Description(const Json &request)
        : key(request.at("key")), role(request.at("role")), name(request.at("name")),
          platform(request.at("platform")) {
        if (role != "client" && role != "host")
            throw Rejection("invalid_request");
    }
};
void verify_code(const Address &broker, View key, View code, const Json &request) {
    auto public_key = identity::PublicKey::parse(key);
    if (!public_key.verify(identity::Proof::enrollment(broker.origin, code),
                           request.at("signature").get<std::string>()))
        throw Rejection("invalid_request");
}
} // namespace
Json Account::public_info() const {
    return {{"email", email}, {"display_name", name}};
}
Store::Store(const std::filesystem::path &path) {
    auto utf8 = path.u8string();
    sqlite3 *raw = nullptr;
    auto status = sqlite3_open_v2(reinterpret_cast<const char *>(utf8.c_str()), &raw,
                                  SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    database.reset(raw);
    check(raw, status);
    check(raw, sqlite3_busy_timeout(raw, 5000));
    exec(raw, schema);
}
std::optional<Account> Store::add_account(View email, View name, View password, int64_t now) {
    std::array<unsigned char, 16> salt;
    std::array<char, 128> encoded;
    if (RAND_bytes(salt.data(), int(salt.size())) != 1 ||
        argon2id_hash_encoded(2, 19456, 1, password.data(), password.size(), salt.data(), salt.size(), 32,
                              encoded.data(), encoded.size()) != ARGON2_OK)
        throw std::runtime_error("account password encoding");
    if (!Query(db(),
               "INSERT INTO accounts(email,display_name,password_hash,created) VALUES(?,?,?,?) ON "
               "CONFLICT(email) DO NOTHING",
               email, name, View(encoded.data()), now)
             .run())
        return {};
    return account(sqlite3_last_insert_rowid(db()));
}
std::optional<Account> Store::verify(View email, View password) const {
    Query row(db(), "SELECT id,email,display_name,password_hash FROM accounts WHERE email=?", email);
    if (!row.row())
        return {};
    auto hash = row.text(3);
    if (argon2id_verify(hash.c_str(), password.data(), password.size()) != ARGON2_OK)
        return {};
    return row.account();
}
Account Store::account(int64_t id) const {
    Query row(db(), "SELECT id,email,display_name FROM accounts WHERE id=?", id);
    if (!row.row())
        throw std::out_of_range("unknown account");
    return row.account();
}
std::vector<Account> Store::accounts() const {
    std::vector<Account> list;
    Query row(db(), "SELECT id,email,display_name FROM accounts ORDER BY email");
    while (row.row())
        list.push_back(row.account());
    return list;
}
std::vector<DeviceRecord> Store::devices(int64_t owner) const {
    std::vector<DeviceRecord> list;
    Query row(db(),
              "SELECT device_id,account_id,key,role,name,platform,last_seen FROM devices WHERE account_id=? "
              "ORDER BY name",
              owner);
    while (row.row())
        list.push_back(row.device());
    return list;
}
std::optional<DeviceRecord> Store::device(View id) const {
    Query row(db(),
              "SELECT device_id,account_id,key,role,name,platform,last_seen FROM devices WHERE device_id=?",
              id);
    if (!row.row())
        return {};
    return row.device();
}
std::optional<DeviceRecord> Store::by_key(View key) const {
    Query row(db(), "SELECT device_id,account_id,key,role,name,platform,last_seen FROM devices WHERE key=?",
              key);
    if (!row.row())
        return {};
    return row.device();
}
void Store::update(View id, View name, View platform) {
    Query(db(), "UPDATE devices SET name=?,platform=? WHERE device_id=?", name, platform, id).run();
}
void Store::last_seen(View id, int64_t now) {
    Query(db(), "UPDATE devices SET last_seen=? WHERE device_id=?", now, id).run();
}
std::optional<DeviceRecord> Store::remove(View id, bool announce) {
    Transaction tx(db());
    auto record = device(id);
    if (record) {
        if (announce)
            Query(db(),
                  "INSERT INTO device_removals(device_id,account_id,key,role,name,platform,last_seen) SELECT "
                  "device_id,account_id,key,role,name,platform,last_seen FROM devices WHERE device_id=?",
                  id)
                .run();
        Query(db(), "DELETE FROM devices WHERE device_id=?", id).run();
    }
    tx.commit();
    return record;
}
std::vector<DeviceRecord> Store::removals() {
    Transaction tx(db());
    std::vector<DeviceRecord> list;
    Query row(db(), "SELECT device_id,account_id,key,role,name,platform,last_seen FROM device_removals");
    while (row.row())
        list.push_back(row.device());
    Query(db(), "DELETE FROM device_removals").run();
    tx.commit();
    return list;
}
std::string Store::token(int64_t owner, int64_t expires) {
    auto secret = random_token();
    Query(db(), "INSERT INTO enrollment_tokens(token_hash,account_id,expires) VALUES(?,?,?)", digest(secret),
          owner, expires)
        .run();
    return secret;
}
std::string Store::login(int64_t owner, int64_t expires) {
    auto secret = random_token();
    Query(db(), "INSERT INTO web_sessions(token_hash,account_id,expires) VALUES(?,?,?)", digest(secret),
          owner, expires)
        .run();
    return secret;
}
std::optional<int64_t> Store::session(View token, int64_t now) const {
    Query row(db(), "SELECT account_id FROM web_sessions WHERE token_hash=? AND expires>?", digest(token),
              now);
    if (!row.row())
        return {};
    return row.number(0);
}
void Store::logout(View token) {
    Query(db(), "DELETE FROM web_sessions WHERE token_hash=?", digest(token)).run();
}
Json Store::register_key(int64_t owner, const Json &profile, int64_t now) {
    Description data(profile);
    std::string id;
    if (auto existing = by_key(data.key)) {
        if (existing->owner != owner)
            throw Rejection("key_in_use");
        id = existing->id;
        update(id, data.name, data.platform);
    } else {
        id = random_id();
        Query(
            db(),
            "INSERT INTO devices(device_id,account_id,key,role,name,platform,enrolled) VALUES(?,?,?,?,?,?,?)",
            id, owner, data.key, data.role, data.name, data.platform, now)
            .run();
    }
    return {{"device_id", id}, {"account", account(owner).public_info()}};
}
Json Store::authorize(const Address &broker, const Json &request, int64_t now) {
    Description profile(request);
    identity::PublicKey::parse(profile.key);
    auto code = random_token(), user = user_code();
    Query(db(),
          "INSERT INTO device_codes(device_code,user_code,key,role,name,platform,expires,interval,state) "
          "VALUES(?,?,?,?,?,?,?,5,'pending')",
          code, user, profile.key, profile.role, profile.name, profile.platform, now + 600)
        .run();
    return {{"device_code", code},
            {"user_code", user},
            {"verification_uri", broker.origin + "/device"},
            {"verification_uri_complete", broker.origin + "/device?code=" + user},
            {"interval", 5u},
            {"expires_in", 600u}};
}
std::optional<Json> Store::pending(View code, int64_t now) const {
    Query row(
        db(),
        "SELECT key,role,name,platform FROM device_codes WHERE user_code=? AND state='pending' AND expires>?",
        normalize(code), now);
    if (!row.row())
        return {};
    return Json{
        {"key", row.text(0)}, {"role", row.text(1)}, {"name", row.text(2)}, {"platform", row.text(3)}};
}
bool Store::decide(View code, int64_t owner, bool approve, int64_t now) {
    return Query(db(),
                 "UPDATE device_codes SET state=?,account_id=? WHERE user_code=? AND state='pending' AND "
                 "expires>?",
                 View(approve ? "approved" : "declined"), owner, normalize(code), now)
        .run();
}
Json Store::poll(const Address &broker, const Json &request, int64_t now) {
    auto code = request.at("device_code").get<std::string>();
    Transaction tx(db());
    Query row(db(),
              "SELECT key,role,name,platform,expires,interval,last_poll,state,account_id FROM device_codes "
              "WHERE device_code=?",
              code);
    if (!row.row())
        throw Rejection("invalid_token");
    auto key = row.text(0);
    verify_code(broker, key, code, request);
    auto discard = [&] { Query(db(), "DELETE FROM device_codes WHERE device_code=?", code).run(); };
    if (row.number(4) <= now) {
        discard();
        tx.commit();
        throw Rejection("expired_token");
    }
    auto interval = row.number(5);
    bool fast = !row.missing(6) && now + 1 < row.number(6) + interval;
    Query(db(), "UPDATE device_codes SET last_poll=?,interval=? WHERE device_code=?", now,
          interval + (fast ? 5 : 0), code)
        .run();
    if (fast) {
        tx.commit();
        throw Rejection("slow_down");
    }
    auto state = row.text(7);
    if (state == "declined") {
        discard();
        tx.commit();
        throw Rejection("access_denied");
    }
    if (state != "approved" || row.missing(8)) {
        tx.commit();
        throw Rejection("authorization_pending");
    }
    Json device = {{"key", key}, {"role", row.text(1)}, {"name", row.text(2)}, {"platform", row.text(3)}};
    auto result = register_key(row.number(8), device, now);
    discard();
    tx.commit();
    return result;
}
Json Store::enroll(const Address &broker, const Json &request, int64_t now) {
    auto token = request.at("token").get<std::string>();
    auto hash = digest(token);
    verify_code(broker, request.at("key").get<std::string>(), token, request);
    Transaction tx(db());
    Query row(db(), "SELECT account_id,expires FROM enrollment_tokens WHERE token_hash=?", hash);
    if (!row.row())
        throw Rejection("invalid_token");
    if (row.number(1) <= now)
        throw Rejection("expired_token");
    auto result = register_key(row.number(0), request, now);
    Query(db(), "DELETE FROM enrollment_tokens WHERE token_hash=?", hash).run();
    tx.commit();
    return result;
}
void Store::purge(int64_t now) {
    Transaction tx(db());
    Query(db(), "DELETE FROM enrollment_tokens WHERE expires<=?", now).run();
    Query(db(), "DELETE FROM device_codes WHERE expires<=?", now).run();
    Query(db(), "DELETE FROM web_sessions WHERE expires<=?", now).run();
    tx.commit();
}
} // namespace arc::broker
