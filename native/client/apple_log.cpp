// SPDX-License-Identifier: MPL-2.0
#include "desktoparc.h"
#include <rtc/global.hpp>
#include <os/log.h>
#include <cstdlib>
#include <string_view>

namespace {
using Level = rtc::LogLevel;
Level threshold(os_log_t log) {
    auto setting = std::getenv("DESKTOPARC_LOG");
    if (!setting)
        return Level::Info;
    std::string_view value(setting);
    if (value == "off")
        return Level::None;
    if (value == "error")
        return Level::Error;
    if (value == "warn")
        return Level::Warning;
    if (value == "debug")
        return Level::Debug;
    if (value == "trace")
        return Level::Verbose;
    if (value != "info")
        os_log_error(log, "Unknown DESKTOPARC_LOG level. Using info.");
    return Level::Info;
}
} // namespace

void arc_client_start_logging() {
    static os_log_t log = os_log_create("org.desktoparc.client", "core");
    rtc::InitLogger(threshold(log), [](Level level, const std::string &message) {
        auto type = level <= Level::Error  ? OS_LOG_TYPE_ERROR
                    : level <= Level::Info ? OS_LOG_TYPE_DEFAULT
                                           : OS_LOG_TYPE_DEBUG;
        // Transport diagnostics may contain network addresses and device names.
        os_log_with_type(log, type, "%{private}s", message.c_str());
    });
}
