// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.pb.h"
#include "worker_channel.hpp"

namespace arc::broker {
void serve_enrollment(ipc::WorkerChannel &, const desktoparc::worker::v1::BrokerOpen &);
} // namespace arc::broker
