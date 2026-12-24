// SPDX-License-Identifier: MPL-2.0
#include "store.hpp"
#include "temp.hpp"
#include <source_location>
#include <future>
using namespace arc::broker;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("broker persistence at line " + std::to_string(where.line()));
}
void reject(View reason, auto fn) {
    try {
        fn();
    } catch (const Rejection &error) {
        check(reason == error.what());
        return;
    }
    throw std::runtime_error("accepted invalid request");
}
int main(int argc, char **argv) {
    check(argc == 2);
    arc::test::Temp temp;
    auto path = temp.root / "broker.sqlite";
    auto broker = Address::parse("https://broker.test");
    Profile host{arc::identity::Device::generate(), arc::wire::DeviceRole::Host, "Host", "Windows"};
    Profile client{arc::identity::Device::generate(), arc::wire::DeviceRole::Client, "Client", "Mac"};
    std::string login, id, token;
    {
        Store first(path);
        auto owner = first.add_account("demo@example.test", "Demo", "test-only-password", 10).value();
        check(owner.id == 1 && first.verify(owner.email, "test-only-password")->id == 1);
        check(!first.add_account("DEMO@example.test", "duplicate", "test", 10));
        check(first.add_account("other@example.test", "Other", "other-password", 10)->id == 2);
        login = first.login(owner.id, 1000);
        auto secret = first.token(owner.id, 50);
        auto request = host.enroll(broker, secret);
        reject("invalid_request",
               [&] { first.enroll(Address::parse("https://elsewhere.test"), request, 10); });
        id = first.enroll(broker, request, 10).at("device_id").get<std::string>();
        reject("invalid_token", [&] { first.enroll(broker, request, 10); });
        token = first.token(1, 1000);
    }
    // Substitute an encoded password from the historical broker in the disposable store.
    auto encoded = arc::test::read(argv[1]);
    if (encoded.ends_with('\n'))
        encoded.pop_back();
    sqlite3 *db;
    check(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    sqlite3_stmt *statement;
    check(sqlite3_prepare_v2(db, "UPDATE accounts SET password_hash=? WHERE id=1", -1, &statement, nullptr) ==
          SQLITE_OK);
    check(sqlite3_bind_text(statement, 1, encoded.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    check(sqlite3_step(statement) == SQLITE_DONE);
    sqlite3_finalize(statement);
    sqlite3_close(db);
    Store store(path);
    check(store.verify("Demo@example.test", "test-only-password")->name == "Demo" &&
          !store.verify("demo@example.test", "incorrect"));
    check(store.accounts().size() == 2 && store.devices(1).size() == 1 &&
          store.device(id)->key == host.key.public_key().encode());
    check(store.session(login, 500) == 1 && !store.session(login, 1000));
    store.logout(login);
    check(!store.session(login, 600));
    auto other = store.token(2, 1000);
    reject("key_in_use", [&] { store.enroll(broker, host.enroll(broker, other), 800); });
    auto expired = store.token(2, 5);
    reject("expired_token", [&] { store.enroll(broker, host.enroll(broker, expired), 5); });
    auto approval = store.authorize(broker, client.describe(), 800);
    auto code = approval.at("device_code").get<std::string>();
    auto user = approval.at("user_code").get<std::string>();
    auto poll = client.poll(broker, code);
    reject("authorization_pending", [&] { store.poll(broker, poll, 800); });
    reject("slow_down", [&] { store.poll(broker, poll, 801); });
    check(store.decide(user, 1, true, 802) && !store.decide(user, 2, true, 802));
    reject("invalid_request", [&] { store.poll(broker, host.poll(broker, code), 813); });
    auto client_id = store.poll(broker, poll, 813).at("device_id").get<std::string>();
    check(store.device(client_id)->owner == 1);
    reject("invalid_token", [&] { store.poll(broker, poll, 814); });
    auto denied = store.authorize(broker, host.describe(), 810);
    check(store.decide(denied.at("user_code").get<std::string>(), 1, false, 811));
    reject("access_denied",
           [&] { store.poll(broker, host.poll(broker, denied.at("device_code").get<std::string>()), 812); });
    auto attempt = [&] {
        Store concurrent(path);
        try {
            return concurrent.enroll(broker, host.enroll(broker, token), 900).at("device_id") == id;
        } catch (const Rejection &e) {
            check(View(e.what()) == "invalid_token");
            return false;
        }
    };
    auto first = std::async(std::launch::async, attempt);
    auto second = std::async(std::launch::async, attempt);
    check(first.get() != second.get());
    store.last_seen(id, 901);
    check(store.remove(id, true)->last_seen == 901 && !store.device(id));
    check(store.removals().at(0).id == id && store.removals().empty());
    store.purge(2000);
    check(store.devices(1).size() == 1 && store.devices(2).empty());
}
