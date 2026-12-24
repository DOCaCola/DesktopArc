// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <iosfwd>
#include <span>
namespace arc::sim {
void summarize(std::span<char *> folders, std::ostream &out);
}
