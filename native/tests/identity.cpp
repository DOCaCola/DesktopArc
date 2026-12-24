// SPDX-License-Identifier: MPL-2.0
#include "direct.hpp"
#include "temp.hpp"
#include <future>
#include <sys/stat.h>
using namespace arc::identity;
using namespace arc::direct;
void check(bool ok) {
    if (!ok)
        throw std::runtime_error("identity mismatch");
}
template <class E = std::exception> void reject(auto fn) {
    try {
        fn();
    } catch (const E &) {
        return;
    }
    throw std::runtime_error("invalid identity accepted");
}
int main(int argc, char **argv) {
    check(argc == 2);
    std::ifstream in(argv[1]);
    std::array<std::string, 9> fixture;
    for (auto &line : fixture)
        check(bool(std::getline(in, line)));
    std::array<uint8_t, 32> bytes;
    bytes.fill(0x35);
    auto device = Device::from_scalar(bytes);
    auto pub = PublicKey::parse(fixture[0]);
    auto fp = Fingerprint::parse(fixture[1]);
    check(device.public_key().encode() == fixture[0] && pub.fingerprint() == fp && fp.hex() == fixture[1] &&
          fp.short_id() == fixture[2] && fp.groups() == fixture[3]);
    std::string sdp = "v=0\r\na=fingerprint:sha-256 01:23:AB\r\n";
    auto origin = "https://broker.test";
    std::array proofs = {Proof::description(Role::Host, sdp), Proof::description(Role::Client, sdp),
                         Proof::challenge(fp, "example"), Proof::broker(origin, "example"),
                         Proof::enrollment(origin, "example")};
    auto other = Device::generate().public_key();
    for (size_t i = 0; i < proofs.size(); ++i) {
        auto sig = device.sign(proofs[i]);
        check(pub.verify(proofs[i], sig) && !other.verify(proofs[i], sig));
        for (size_t j = 0; j < proofs.size(); ++j)
            check(pub.verify(proofs[i], fixture[j + 4]) == (i == j));
    }
    check(!pub.verify(Proof::broker("https://other.test", "example"), fixture[7]));
    check(!pub.verify(Proof::enrollment("https://other.test", "example"), fixture[8]));
    check(!pub.verify(Proof::challenge(other.fingerprint(), "example"), fixture[6]));
    reject([] { Proof::description(Role::Host, "v=0"); });
    reject([&] { Proof::description(Role::Host, sdp + "a=fingerprint:sha-256 AB:CD"); });
    reject([&] { PublicKey::parse(fixture[0] + "="); });
    reject([] { Device::from_scalar(std::array<uint8_t, 32>{}); });
    auto greeting = hello(device, "Test");
    reject<ChangedKey>([&] { Peer::accept(greeting, Role::Host, other.fingerprint()); });
    auto peer = Peer::accept(greeting, Role::Host, fp);
    auto valid = sign(device, Role::Host, Kind::Offer, sdp);
    check(peer.verify(Kind::Offer, valid) == sdp);
    reject([&] { peer.verify(Kind::Answer, valid); });
    reject([&] { peer.verify(Kind::Offer, sign(device, Role::Client, Kind::Offer, sdp)); });
    valid.replace(valid.find("01:23"), 5, "02:34");
    reject([&] { peer.verify(Kind::Offer, valid); });

    arc::test::Temp temp;
    auto path = temp.root / "keys" / "device";
    std::array<std::future<Fingerprint>, 8> runs;
    for (auto &run : runs)
        run = std::async(std::launch::async,
                         [&] { return Device::load_or_create(path).public_key().fingerprint(); });
    auto saved = Device::load_or_create(path);
    for (auto &run : runs)
        check(run.get() == saved.public_key().fingerprint());
    struct stat status;
    check(!stat(path.c_str(), &status) && status.st_size == 32 && (status.st_mode & 0777) == 0600);
    auto link = temp.root / "link";
    std::filesystem::create_symlink(path, link);
    reject([&] { Device::load_or_create(link); });
    std::ofstream(path, std::ios::binary) << std::string(32, '5');
    check(Device::load_or_create(path).public_key().fingerprint() == fp);
    std::ofstream(path, std::ios::binary) << "corrupt";
    reject([&] { Device::load_or_create(path); });
    check(arc::test::read(path) == "corrupt");
}
