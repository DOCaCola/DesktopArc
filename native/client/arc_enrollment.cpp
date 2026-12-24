// SPDX-License-Identifier: MPL-2.0
#include "arc_enrollment.h"
#include "stream_session.hpp"
#include <cstdio>

struct ArcEnrollment {
    std::stop_source stop;
    char error[512]{};
};

ArcEnrollment *arc_enrollment_create() try { return new ArcEnrollment; } catch (...) {
    return nullptr;
}

const char *arc_enrollment_run(ArcEnrollment *job, const char *url, const char *proxy, const char *key_path,
                               const char *device_name, void *context, ArcApprovalCode prompt,
                               ArcEnrolled enrolled) {
    try {
        arc::client::SessionConfig config;
        config.key = key_path;
        config.device_name = device_name;
        auto &route = config.broker.emplace();
        route.address = arc::broker::Address::parse(url);
        if (proxy)
            route.proxy = proxy;
        auto account = arc::client::enroll_device(
            config,
            [&](const std::string &origin, const std::string &code, std::chrono::seconds duration) {
                prompt(context, origin.c_str(), code.c_str(), static_cast<uint32_t>(duration.count()));
            },
            job->stop.get_token());
        if (!job->stop.stop_requested())
            enrolled(context, account.device_id.c_str(), account.email.c_str(), account.display_name.c_str());
    } catch (const std::exception &error) {
        std::snprintf(job->error, sizeof job->error, "%s", error.what());
    } catch (...) {
        std::snprintf(job->error, sizeof job->error, "broker enrollment failed");
    }
    return !job->stop.stop_requested() && *job->error ? job->error : nullptr;
}

void arc_enrollment_cancel(ArcEnrollment *job) {
    job->stop.request_stop();
}
void arc_enrollment_destroy(ArcEnrollment *job) {
    delete job;
}
