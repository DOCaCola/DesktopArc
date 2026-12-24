// SPDX-License-Identifier: MPL-2.0
// Hold the simulated network until the SCTP congestion window is full.
// Several complete file records and one control record must then compete.
#include "sctp_pair.hpp"

namespace {
void run(struct socket *sender, struct socket *receiver) {
    for (unsigned id = 1; id <= 4; ++id)
        send_record(sender, 2, uint8_t(id), chunk);
    send_record(sender, 0, 99, 32);
    unsigned files = 0, controls = 0, preceding = 0;
    for (unsigned turn = 0; turn < 1000 && files + controls < 5; ++turn) {
        deliver();
        usrsctp_handle_timers(10);
        std::array<uint8_t, chunk> payload;
        sctp_rcvinfo info{};
        socklen_t length = sizeof(info);
        unsigned type = 0;
        int flags = 0;
        auto count = usrsctp_recvv(receiver, payload.data(), payload.size(), nullptr, nullptr, &info, &length,
                                   &type, &flags);
        if (count < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
            continue;
        require(count > 0 && (flags & MSG_EOR) && type == SCTP_RECVV_RCVINFO, "incomplete record");
        if (info.rcv_sid == 0) {
            require(count == 32 && controls == 0, "control record");
            ++controls;
            preceding = files;
        } else {
            require(info.rcv_sid == 2 && count == chunk && files < 4, "file record");
            ++files;
        }
        for (ssize_t i = 0; i < count; ++i)
            require(payload[i] == (info.rcv_sid == 0 ? 99 : files), "order or payload corruption");
    }
    require(files == 4 && controls == 1, "incomplete delivery");
    std::cout << "Control delivered after " << preceding << " of 4 files\n";
    require(preceding == 1, "control waited beyond the fragmented message");
}
} // namespace
int main() try {
    with_pair(run);
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
